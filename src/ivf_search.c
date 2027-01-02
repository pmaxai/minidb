/* Vector index method `ivf`: the exact clustered search (see ivf.h). */
#include "ivf_int.h"
#include "colcache.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "distance.h"
#include "util.h"

/* ---- search ---- */

/* Counts for MINIDB_VTIME (per thread; read and reset by vindex.c): the
 * products of a search with groups' centres and with lists' centroids or
 * means. */
_Thread_local long ivf_tree_groups, ivf_tree_lists;

/* ord[] as a min-heap on lb: lists are taken nearest bound first and
 * usually only a few are, so heapifying (O(n)) and popping beats sorting
 * all ~900 (qsort with a comparator call: ~80 µs, a quarter of a query). */
/* Nearest bound first; of equal bounds (0 for every list or group the
 * query is inside of, and one far row makes a list that wide) the nearest
 * centre: its rows give the k-th distance that excludes the others. */
static inline bool ord_less(const IvfOrder *a, const IvfOrder *b) {
    return a->lb < b->lb || (a->lb == b->lb && a->dlo < b->dlo);
}

static void ord_down(IvfOrder *h, int n, int i) {
    IvfOrder x = h[i];
    for (;;) {
        int l = 2 * i + 1;
        if (l >= n) break;
        if (l + 1 < n && ord_less(&h[l + 1], &h[l])) l++;
        if (!ord_less(&h[l], &x)) break;
        h[i] = h[l];
        i = l;
    }
    h[i] = x;
}

void ivf_ord_heapify(IvfOrder *h, int n) {
    for (int i = n / 2; i-- > 0;) ord_down(h, n, i);
}

IvfOrder ivf_ord_pop(IvfOrder *h, int *n) {
    IvfOrder top = h[0];
    h[0] = h[--*n];
    if (*n > 1) ord_down(h, *n, 0);
    return top;
}

static void ord_push(IvfOrder *h, int *n, IvfOrder x) {
    int i = (*n)++;
    while (i > 0 && ord_less(&x, &h[(i - 1) / 2])) {
        h[i] = h[(i - 1) / 2];
        i = (i - 1) / 2;
    }
    h[i] = x;
}

void ivf_heap_down(double *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        if (l < n && h[l] > h[m]) m = l;
        if (l + 1 < n && h[l + 1] > h[m]) m = l + 1;
        if (m == i) return;
        double tmp = h[i];
        h[i] = h[m];
        h[m] = tmp;
        i = m;
    }
}

bool ivf_query(bool l2, const float *q, uint32_t dims, float *qn) {
    double ss = 0;
    for (uint32_t i = 0; i < dims; i++) ss += (double)q[i] * q[i];
    if (l2) {
        memcpy(qn, q, sizeof(float) * dims);
        return ss < (double)IVF_LARGE;
    }
    if (!(ss > 0)) return false;
    for (uint32_t i = 0; i < dims; i++) qn[i] = (float)(q[i] / sqrt(ss));
    return true;
}

/* Members ahead whose int8 bound data is prefetched (scattered rows:
 * every line of the codes is a miss). */
#ifndef IVF_PF
#define IVF_PF 8
#endif
/* Rows that passed their bound, read together (their misses overlap). */
#ifndef IVF_BATCH
#define IVF_BATCH 4
#endif

/* The members [*from, *to) of the list o that the k-th distance kth does not
 * exclude (list bound and annulus). */
static void annulus(const Ivf *ix, const IvfOrder *o, double kth, uint32_t *from, uint32_t *to) {
    *from = *to = 0;
    if (o->lb > kth + 1e-6 + 1e-6 * kth || o->list < 0) return;
    const IvfList *L = &ix->lists[o->list];
    double lo, hi;
    ivf_annulus(ix->l2, ix->flat, kth, o->dlo, o->dhi, &lo, &hi);
    uint32_t a = 0, b = L->n;
    while (a < b) {
        const uint32_t mid = (a + b) / 2;
        if (L->r[mid] < lo) a = mid + 1;
        else b = mid;
    }
    *from = a;
    b = L->n;
    while (a < b) {
        const uint32_t mid = (a + b) / 2;
        if (L->r[mid] <= hi) a = mid + 1;
        else b = mid;
    }
    *to = a;
}

/* … of all the lists ord[0..n) (any order; no groups among those within kth). */
static size_t annulus_rows(const Ivf *ix, const IvfOrder *ord, int n, double kth) {
    size_t total = 0;
    uint32_t from, to;
    for (int i = 0; i < n; i++) {
        annulus(ix, &ord[i], kth, &from, &to);
        total += to - from;
    }
    return total;
}

/* Up to IVF_LOOKS of those total rows, one out of each stretch. */
static size_t annulus_some(const Ivf *ix, const IvfOrder *ord, int n, double kth, size_t total, uint32_t *pos) {
    const size_t step = total / IVF_LOOKS + 1;
    size_t at = step / 2, seen = 0, m = 0;
    uint32_t from, to;
    for (int i = 0; i < n; i++) {
        annulus(ix, &ord[i], kth, &from, &to);
        for (; at < seen + (to - from); at += step) pos[m++] = slots_pos(&ix->slots, ix->lists[ord[i].list].ent[from + (at - seen)]);
        seen += to - from;
    }
    return m;
}

/* All rows of those lists: at least annulus_rows, without reading them. */
static size_t bound_rows(const Ivf *ix, const IvfOrder *ord, int n, double kth) {
    size_t total = 0;
    for (int i = 0; i < n; i++) {
        if (!(ord[i].lb > kth + 1e-6 + 1e-6 * kth) && ord[i].list >= 0) total += ix->lists[ord[i].list].n;
    }
    return total;
}

void ivf_top_init(IvfTop *t, size_t k, Arena *a) {
    *t = (IvfTop){arena_alloc_raw(a, sizeof(double) * (k + 1)), 0, k, NULL, 0, 64, a, false};
    t->cand = arena_alloc_raw(a, sizeof(IvfCand) * t->cap);
}

void ivf_top_add(IvfTop *t, double d, uint32_t pos) {
    if (t->fixed) {
        if (d > t->h[0]) return;
    } else if (t->hn < t->k) {
        t->h[t->hn++] = d;
        if (t->hn == t->k) {
            for (size_t i = t->k / 2; i-- > 0;) ivf_heap_down(t->h, t->k, i);
        }
    } else if (d < t->h[0]) {
        t->h[0] = d;
        ivf_heap_down(t->h, t->k, 0);
    } else if (d > t->h[0]) {
        return;
    }
    if (t->nc == t->cap) {
        t->cand = arena_realloc(t->a, t->cand, sizeof(IvfCand) * t->cap, sizeof(IvfCand) * t->cap * 2);
        t->cap *= 2;
    }
    t->cand[t->nc++] = (IvfCand){d, pos};
}

bool ivf_exact(const Ivf *ix, const IvfEntry *e, int col, const float *q, double *d) {
    const float *v = e->row->vals[col].u.v;
    if (!ix->l2) return distance_cosine(v, q, ix->dims, d);
    *d = distance_l2(v, q, ix->dims);
    return true;
}

/* The rows of the entries pend[0 .. np) through keep and their exact
 * distances into top. With several, their row headers and then their
 * vectors are prefetched first, so the misses overlap. */
extern _Thread_local long ivf_walk_exact; /* (ivf_walk.c: counts for MINIDB_VTIME) */

static bool top_rows(const Ivf *ix, int col, const float *q, uint32_t dims, IvfKeep keep, void *ud, IvfTop *top,
                     const uint32_t *pend, int np) {
    ivf_walk_exact += np;
    if (np > 1) {
        for (int i = 0; i < np; i++) __builtin_prefetch(ix->ent[pend[i]].row);
        for (int i = 0; i < np; i++) {
            const char *v = (const char *)ix->ent[pend[i]].row->vals[col].u.v;
            for (uint32_t o = 0; o < dims * 4; o += 64) __builtin_prefetch(v + o);
        }
    }
    for (int i = 0; i < np; i++) {
        const IvfEntry *e = &ix->ent[pend[i]];
        const uint32_t pos = slots_pos(&ix->slots, pend[i]);
        if (keep) {
            bool err = false;
            if (!keep(ud, pos, &err)) {
                if (err) return false;
                continue;
            }
        }
        double d;
        if (!ivf_exact(ix, e, col, q, &d)) return false;
        ivf_top_add(top, d, pos);
    }
    return true;
}

/* The positions (ascending) of the rows within the k-th distance. */
static bool top_out(const IvfTop *t, Arena *a, uint32_t **pos, size_t *n) {
    double kth = t->hn == t->k ? t->h[0] : INFINITY;
    uint32_t *out = arena_alloc_raw(a, sizeof(uint32_t) * (t->nc + 1));
    size_t no = 0;
    for (size_t i = 0; i < t->nc; i++) {
        if (t->cand[i].d <= kth) out[no++] = t->cand[i].pos;
    }
    u32_sort(out, no);
    *pos = out;
    *n = no;
    return true;
}

typedef struct ProbeCand {
    double d2;
    int list;
} ProbeCand;

static int by_d2(const void *a, const void *b) {
    double x = ((const ProbeCand *)a)->d2, y = ((const ProbeCand *)b)->d2;
    return (x > y) - (x < y);
}

int ivf_probe_lists(const Ivf *ix, const float *qn, Arena *a, int **lists, double **d2s) {
    enum { GROUPS = 6 };
    if (!ix->coarse || ix->ncoarse <= GROUPS) return -1;
    uint32_t dims = ix->dims;
    double qq = ivf_dotf(qn, qn, dims);
    int top[GROUPS], nt = 0;
    double td[GROUPS];
    for (int g = 0; g < ix->ncoarse; g++) {
        const float *c = ix->coarse + (size_t)g * dims;
        double d = qq + ivf_dotf(c, c, dims) - 2.0 * ivf_dotf(qn, c, dims);
        if (nt < GROUPS) {
            top[nt] = g, td[nt++] = d;
            continue;
        }
        int w = 0;
        for (int i = 1; i < GROUPS; i++) {
            if (td[i] > td[w]) w = i;
        }
        if (d < td[w]) top[w] = g, td[w] = d;
    }
    size_t total = 0;
    for (int i = 0; i < nt; i++) total += ix->gstart[top[i] + 1] - ix->gstart[top[i]];
    ProbeCand *pc = arena_alloc_raw(a, sizeof(ProbeCand) * (total + 1));
    size_t m = 0;
    for (int i = 0; i < nt; i++) {
        uint32_t x = ix->gstart[top[i]], end = ix->gstart[top[i] + 1];
        for (; x + 4 <= end; x += 4) {
            const float *c4[4];
            float d4[4];
            for (int j = 0; j < 4; j++) c4[j] = ix->cent + (size_t)ix->gmem[x + j] * dims;
            ivf_dot4(qn, c4, dims, d4);
            for (int j = 0; j < 4; j++) {
                int c = (int)ix->gmem[x + j];
                pc[m++] = (ProbeCand){qq + ix->cnorm[c] - 2.0 * d4[j], c};
            }
        }
        for (; x < end; x++) {
            int c = (int)ix->gmem[x];
            pc[m++] = (ProbeCand){qq + ix->cnorm[c] - 2.0 * ivf_dotf(qn, ix->cent + (size_t)c * dims, dims), c};
        }
    }
    qsort(pc, m, sizeof *pc, by_d2);
    *lists = arena_alloc_raw(a, sizeof(int) * (m + 1));
    *d2s = arena_alloc_raw(a, sizeof(double) * (m + 1));
    for (size_t i = 0; i < m; i++) (*lists)[i] = pc[i].list, (*d2s)[i] = pc[i].d2;
    return (int)m;
}

const uint16_t *ivf_center_dots(const Ivf *ix, const float *qn, Arena *a, float *qc, double *err, double *norm) {
    double e, n;
    if (!ix->cent16) {
        ivf_dots(qn, ix->cent, ix->dims, ix->nlist, qc);
        return NULL;
    }
    uint16_t *qb = arena_alloc_raw(a, sizeof(uint16_t) * ix->dpad);
    ivf_bf16_row(qn, ix->dims, ix->dpad, qb, err ? err : &e, norm ? norm : &n);
    ivf_dots_bf16(qb, ix->cent16, ix->dpad, ix->nlist, qc);
    return qb;
}

void ivf_center_bounds(const Ivf *ix, const float *qn, Arena *a, float *qc, double *err, double *norm, const float **cerr) {
    if (ix->cent8) { /* 768 KB instead of 1.5 MB for 2000 x 384: the pass waits for memory */
        float step;
        const uint8_t *q8 = ivf_bytes_query(qn, ix->dims, a, &step);
        ivf_bytes_query_err(qn, ix->dims, q8, step, err, norm);
        ivf_bytes_dots(ix->cent8, q8, step, a, qc);
        *cerr = ix->cerr8;
        return;
    }
    ivf_center_dots(ix, qn, a, qc, err, norm);
    *cerr = ix->cent16 ? ix->cerr : NULL;
}

void ivf_center_d2(const Ivf *ix, const float *qn, Arena *a, double *d2) {
    float *qc = arena_alloc_raw(a, sizeof(float) * (size_t)(ix->nlist + 4));
    ivf_center_dots(ix, qn, a, qc, NULL, NULL);
    double qq = ivf_dotf(qn, qn, ix->dims);
    for (int c = 0; c < ix->nlist; c++) d2[c] = qq + ix->cnorm[c] - 2.0 * qc[c];
}

bool ivf_estimates(const Ivf *ix, const IvfMode *mode) {
    return mode && mode->miss > 0 && mode->share > 0 && ix->est;
}

/* The squared L2 distances from the query to the centroids, as intervals:
 * |q − c|² = |q|² + |c|² − 2 q·c (float dot products; slack below);
 * bf16: q·c = q̃·c̃ + (q − q̃)·c + q̃·(c − c̃), so |q·c − q̃·c̃| ≤
 * |q − q̃||c| + |q̃||c − c̃| (Cauchy–Schwarz), plus the f32 sums' rounding
 * of q̃·c̃ (< 64 · 2^-24 · |q̃||c̃|); 8 bits: the products of integers are
 * exact, the scaling rounds. Returns the list with the least d2hi. */
static int center_d2(const Ivf *ix, double qq, const float *restrict qc, const float *restrict cerr, double eq,
                     double nqb, double *restrict d2lo, double *restrict d2hi) {
    const float *restrict cnorm = ix->cnorm, *restrict cnr = ix->cnr;
    const int n = ix->nlist;
    if (cerr && cnr) {
        enum { W = 8 }; /* (blocks of a fixed size: the compiler makes them vector code) */
        int c = 0;
        for (; c + W <= n; c += W) {
            for (int i = 0; i < W; i++) {
                const double nc = cnr[c + i], ce = cerr[c + i], cn = cnorm[c + i];
                const double e = 2.0 * (eq * nc + nqb * ce + 4e-6 * nqb * (nc + ce)) + ivf_d2_error(qq, cn);
                const double d2 = qq + cn - 2.0 * qc[c + i];
                d2lo[c + i] = d2 - e, d2hi[c + i] = d2 + e;
            }
        }
        for (; c < n; c++) {
            const double err = eq * cnr[c] + nqb * cerr[c] + 4e-6 * nqb * (cnr[c] + cerr[c]);
            const double e = 2.0 * err + ivf_d2_error(qq, cnorm[c]), d2 = qq + cnorm[c] - 2.0 * qc[c];
            d2lo[c] = d2 - e, d2hi[c] = d2 + e;
        }
    } else {
        for (int c = 0; c < n; c++) {
            double err = 0;
            if (cerr) {
                const double nc = sqrt((double)cnorm[c]) * (1 + 1e-6);
                err = eq * nc + nqb * cerr[c] + 4e-6 * nqb * (nc + cerr[c]);
            }
            const double e = 2.0 * err + ivf_d2_error(qq, cnorm[c]), d2 = qq + cnorm[c] - 2.0 * qc[c];
            d2lo[c] = d2 - e, d2hi[c] = d2 + e;
        }
    }
    int best = 0;
    double least = d2hi[0];
    for (int c = 1; c < n; c++) {
        if (d2hi[c] < least) least = d2hi[c], best = c;
    }
    return best;
}

/* List c's place in the order: its least member distance (in the metric:
 * cosine = |x̂ − q̂|² / 2) and the bounds of its centroid's distance. */
static IvfOrder list_order(const Ivf *ix, int c, double d2lo, double d2hi) {
    const double dlo = sqrt(d2lo > 0 ? d2lo : 0), dhi = sqrt(d2hi > 0 ? d2hi : 0);
    const double lb = ivf_least(ix->flat, dlo, ix->lists[c].radius);
    return (IvfOrder){ix->l2 ? lb : lb * lb / 2, dlo, dhi, c};
}


/* Group g's place in the order: no row of its lists is nearer than that. */
static IvfOrder group_order(const Ivf *ix, int g, double d2lo, double d2hi) {
    const double dlo = sqrt(d2lo > 0 ? d2lo : 0), dhi = sqrt(d2hi > 0 ? d2hi : 0);
    double lb = dlo - ivf_groups_radius(ix->groups, g) * (1 + 1e-6) - 1e-4;
    if (lb < 0) lb = 0;
    return (IvfOrder){ix->l2 ? lb : lb * lb / 2, dlo, dhi, -1 - g};
}

/* List c's place in the order from the float product with its centroid
 * (for the lists of an opened group: few, and exact up to their rounding). */
static IvfOrder list_scored(const Ivf *ix, int c, const float *qn, double qq) {
    const double cn = ix->cnorm[c], e = ivf_d2_error(qq, cn);
    const double d2 = qq + cn - 2.0 * ivf_dotf(qn, ix->cent + (size_t)c * ix->dims, ix->dims);
    return list_order(ix, c, d2 - e, d2 + e);
}

/* A group has come up in the order: its lists into it. */
static void open_group(const Ivf *ix, int g, const float *qn, double qq, IvfOrder *ord, int *nord) {
    uint32_t n;
    const uint32_t *lists = ivf_groups_lists(ix->groups, g, &n);
    ivf_tree_lists += n;
    for (uint32_t i = 0; i < n; i++) ord_push(ord, nord, list_scored(ix, (int)lists[i], qn, qq));
}

static int center_d2(const Ivf *ix, double qq, const float *restrict qc, const float *restrict cerr, double eq,
                     double nqb, double *restrict d2lo, double *restrict d2hi);

/* The order without groups after all: every list not read yet, by the
 * pass over all centroids (as a search without groups begins): when the
 * groups that may still matter hold so many of the lists that one pass
 * costs less than opening them (a query far from every cluster, as a
 * rule). */
static void flatten(const Ivf *ix, const float *qn, double qq, const bool *done, IvfOrder *ord, int *nord, Arena *a) {
    const int nl = ix->nlist;
    float *qc = arena_alloc_raw(a, sizeof(float) * (size_t)(nl + 4));
    double *d2lo = arena_alloc_raw(a, sizeof(double) * (size_t)(nl + 1));
    double *d2hi = arena_alloc_raw(a, sizeof(double) * (size_t)(nl + 1));
    double eq = 0, nqb = 0;
    const float *cerr;
    ivf_center_bounds(ix, qn, a, qc, &eq, &nqb, &cerr);
    center_d2(ix, qq, qc, cerr, eq, nqb, d2lo, d2hi);
    ivf_tree_lists += nl;
    int n = 0;
    for (int c = 0; c < nl; c++) {
        if (!done[c]) ord[n++] = list_order(ix, c, d2lo[c], d2hi[c]);
    }
    *nord = n;
    ivf_ord_heapify(ord, n);
}

/* The walk has to count the rows that may still matter: the groups that
 * the k-th distance does not exclude (all of them would be opened on the
 * way) are replaced by their lists now, or the order is made without
 * groups when they hold more than a quarter of the lists (*tree false). */
static void open_within(const Ivf *ix, const float *qn, double qq, double kth, const bool *done, IvfOrder *ord, int *nord,
                        Arena *a, bool *tree) {
    const double lim = kth + 1e-6 + 1e-6 * kth;
    int ng = 0;
    uint32_t lists = 0, n;
    for (int i = 0; i < *nord; i++) {
        if (ord[i].list >= 0 || ord[i].lb > lim) continue;
        ivf_groups_lists(ix->groups, -1 - ord[i].list, &n);
        lists += n, ng++;
    }
    if (!ng) return;
    if (lists * 4 > (uint32_t)ix->nlist) {
        flatten(ix, qn, qq, done, ord, nord, a);
        ivf_groups_used(ix->groups, IVF_GROUPS_EXACT, ix->nlist, ix->nlist);
        *tree = false;
        return;
    }
    int *open = arena_alloc_raw(a, sizeof(int) * (size_t)ng), no = 0, m = 0;
    for (int i = 0; i < *nord; i++) {
        if (ord[i].list < 0 && !(ord[i].lb > lim)) open[no++] = -1 - ord[i].list;
        else ord[m++] = ord[i];
    }
    for (int i = 0; i < no; i++) {
        const uint32_t *l = ivf_groups_lists(ix->groups, open[i], &n);
        ivf_tree_lists += n;
        for (uint32_t j = 0; j < n; j++) ord[m++] = list_scored(ix, (int)l[j], qn, qq);
    }
    *nord = m;
    ivf_ord_heapify(ord, m);
}

/* Method centred: the members of a list that their bounds leave wait until
 * the list is through, and then get their exact distances nearest estimate
 * first: the k-th distance is as small as it gets after the first k of them,
 * and most of the others are beyond it by then. (In the order of the list,
 * every row that is nearer than the k-th so far costs an exact distance:
 * some 70 a search before the k-th settles.) */
typedef struct Waiting {
    uint32_t entry; /* with ASKS set: keep has to be asked */
    float lb, est;
} Waiting;
enum { ASKS = 0x80000000u, FIRST_MOST = 32, CENTRED_LEAST = 6 /* rows of a list that pay for its product */ };

/* The `first` with the least estimates to the front, ascending. */
static void nearest_first(Waiting *w, uint32_t n, uint32_t first) {
    if (first > n) first = n;
    for (uint32_t i = 1; i < n; i++) {
        const uint32_t end = i < first ? i : first; /* the sorted ones: w[0 .. end) */
        if (end == first && !(w[i].est < w[first - 1].est)) continue;
        Waiting x = w[i];
        uint32_t at = end;
        if (end == first) w[i] = w[first - 1], at = first - 1; /* (the farthest of them makes room) */
        for (; at && w[at - 1].est > x.est; at--) w[at] = w[at - 1];
        w[at] = x;
    }
}

/* MINIDB_VTIME with MINIDB_IVF_GROUPS=ab: this thread's next search goes
 * without the groups (set by vindex.c, which times both kinds apart). */
_Thread_local bool ivf_groups_skip;
/* … with MINIDB_IVF_SAMPLE=ab: takes its spread as before 2026-12-23 (ivf_est.c). */
_Thread_local bool ivf_sample_lists;
/* … with MINIDB_IVF_SCAN=ab: scans the first codes by planes (ivf_walk.c). */
_Thread_local bool ivf_scan_planes;

/* How many rows the lists and groups that are left have within kth, where the
 * order is a heap: what lies below a bound beyond it is never looked at. More
 * than `most`: some number above it. */
static size_t left_within(const Ivf *ix, const IvfOrder *ord, int n, double kth, size_t most) {
    int next[64], m = 0; /* (one of two children waits at each level) */
    size_t rows = 0;
    if (n) next[m++] = 0;
    while (m && rows <= most) {
        const int i = next[--m];
        if (ord[i].lb > kth) continue;
        if (ord[i].list >= 0) {
            uint32_t from, to;
            annulus(ix, &ord[i], kth, &from, &to);
            rows += to - from;
        } else {
            uint32_t lists;
            const uint32_t *l = ivf_groups_lists(ix->groups, -1 - ord[i].list, &lists);
            for (uint32_t j = 0; j < lists; j++) rows += ix->lists[l[j]].n;
        }
        for (int c = 2 * i + 1; c <= 2 * i + 2 && c < n && m < 64; c++) next[m++] = c;
    }
    return m >= 62 ? most + 1 : rows;
}

/* The exact search: see ivf.h (qn: the query as the index sees it; some: the
 * rows that have a distance). most > 0: only if it reads no more than so many
 * members of the lists; false as soon as it is seen to need more: a few lists
 * tell, as a rule. */
static bool exact_search(const Ivf *ix, int col, const float *q, const float *qn, uint32_t dims, size_t k, IvfKeep keep, void *ud, Arena *a, uint32_t **pos,
                         size_t *n, IvfStats *st, const struct VcQuery *vq, const IvfMode *mode, size_t some, size_t most) {
    const int nprobe = mode ? mode->nprobe : 0;
    const bool range = mode && mode->range;
    /* a level above the lists (ivf_groups.c): the order starts with the
     * groups, and a group that comes up is replaced by its lists. Not for
     * the rows under a distance (the lists that reach that near are known
     * at once) nor with a number of lists to read */
    bool tree = ix->groups && !range && nprobe == 0 && !ivf_groups_skip && ivf_groups_pay(ix->groups, IVF_GROUPS_EXACT);
    const long scored0 = ivf_tree_lists;
    bool *done = NULL; /* with groups: the lists read */
    const int ngroups = tree ? ivf_groups_count(ix->groups) : 0;
    IvfOrder *ord = arena_alloc_raw(a, sizeof(IvfOrder) * (size_t)(ix->nlist + ngroups + 1));
    int nord = ix->nlist;
    int *plist;
    double *pd2;
    int npc = nprobe > 0 ? ivf_probe_lists(ix, qn, a, &plist, &pd2) : -1;
    bool partial = false; /* not every list is a candidate */
    enum { DOUBT_LISTS = 4 };
    bool doubt = false;
    const double qq = ivf_dotf(qn, qn, dims);
    if (tree) {
        double *glo = arena_alloc_raw(a, sizeof(double) * (size_t)(ngroups + 1));
        double *ghi = arena_alloc_raw(a, sizeof(double) * (size_t)(ngroups + 1));
        ivf_groups_d2(ix, qn, qq, a, glo, ghi);
        ivf_tree_groups += ngroups;
        done = arena_alloc(a, sizeof(bool) * (size_t)(ix->nlist + 1));
        for (int g = 0; g < ngroups; g++) ord[g] = group_order(ix, g, glo[g], ghi[g]);
        nord = ngroups;
        /* (no bound of the k-th distance before the first rows: whether
         * the query is far from every cluster is asked after the first lists) */
        doubt = !keep;
        goto walk;
    }
    if (npc >= 0) { /* approximate: only the lists of the nearest coarse groups, nearest centroid first */
        for (int i = 0; i < npc; i++) {
            double d = sqrt(pd2[i] > 0 ? pd2[i] : 0);
            ord[i] = (IvfOrder){pd2[i], d - 1e-3, d + 1e-3, plist[i]};
        }
        nord = npc;
        partial = npc < ix->nlist;
        goto walk;
    }
    float *qc = arena_alloc_raw(a, sizeof(float) * (size_t)(ix->nlist + 4));
    /* qc[c] within qerr[c] of q·c (0 for the f32 products: their rounding
     * is in the slack below) */
    double eq = 0, nqb = 0;
    const float *cerr;
    ivf_center_bounds(ix, qn, a, qc, &eq, &nqb, &cerr);
    /* each list's squared L2 distance from the query to its centroid is in
     * [d2lo, d2hi] (square roots only for the lists that need them) */
    double *d2lo = arena_alloc_raw(a, sizeof(double) * (size_t)(ix->nlist + 1));
    double *d2hi = arena_alloc_raw(a, sizeof(double) * (size_t)(ix->nlist + 1));
    const int best = center_d2(ix, qq, qc, cerr, eq, nqb, d2lo, d2hi);
    nord = 0;
    /* Before reading any row: each list's k members nearest its centroid
     * are within dhi + r[k−1] of the query, so the k-th distance is at
     * most the least such sum u (only lists nearer than the best so far can
     * lower it), and no list whose bound is beyond u is ever read: only
     * those within go into the order (~45 of 2000 lists at 1M rows). If
     * even the rows that bound leaves (annuli) are many, the query may be far
     * from every cluster: the first lists tell, else scan. With a filter the
     * k-th may be farther. */
    if (!keep) {
        double u = range ? 0 : ix->lists[best].n >= k ? sqrt(d2hi[best]) + ix->lists[best].r[k - 1] : INFINITY;
        for (int c = 0; c < ix->nlist && !range; c++) {
            if (!(d2hi[c] < u * u)) continue;
            const IvfList *L = &ix->lists[c];
            const double dhi = sqrt(d2hi[c]);
            if (L->n >= k && dhi + L->r[k - 1] < u) u = dhi + L->r[k - 1];
        }
        if (u < INFINITY) {
            const double um = range ? mode->within : ix->l2 ? u : u * u / 2, lim = um + 1e-6 + 1e-6 * um;
            /* key ≤ lim, where key = max(0, dlo − radius') (squared and halved
             * for cosine): dlo ≤ reach + radius', with some room for rounding */
            const double reach = (ix->l2 ? lim : sqrt(2 * lim)) * (1 + 1e-9) + 1e-12;
            size_t rows = 0;
            const float *restrict rad = ix->rad, *restrict half = ix->half;
            const double halfway = ix->flat ? 1 : ivf_half(reach);
            for (int c = 0; c < ix->nlist; c++) {
                const double r = rad[c] * (1 + 1e-6) + 1e-4, w = ix->flat || r * r + reach * reach > 3.9 ? reach + r : reach * half[c] + r * halfway + 1e-5;
                if (d2lo[c] <= w * w) ord[nord++] = list_order(ix, c, d2lo[c], d2hi[c]), rows += ix->lists[c].n;
            }
            /* (the annuli hold at most all the rows of these lists) */
            doubt = rows > some / 4 && ((mode && mode->look) || annulus_rows(ix, ord, nord, um) > some / 4);
            if (range && doubt) return false;
            if (range && !nord) return true; /* (no list reaches into it) */
            if (range && mode->look) {
                st->rows_tested = annulus_rows(ix, ord, nord, um);
                *pos = arena_alloc_raw(a, sizeof **pos * (IVF_LOOKS + 1));
                *n = annulus_some(ix, ord, nord, um, st->rows_tested, *pos);
                return true;
            }
        }
    }
    if (!nord) {
        for (int c = 0; c < ix->nlist; c++) ord[c] = list_order(ix, c, d2lo[c], d2hi[c]);
        nord = ix->nlist;
    }
walk:
    ivf_ord_heapify(ord, nord);
    IvfTop top;
    ivf_top_init(&top, k, a);
    if (range) {
        top.fixed = true;
        top.h[top.hn++] = mode->within;
    }
    size_t cap_rows = some * 2 / 5; /* past this a parallel scan is faster */
    /* area list_codes: the copies were made for method centred (whose rows
     * tell what their codes miss in two parts); it bounds by them */
    const bool parts = ivf_centred_mode() != 0, centred = parts && !ivf_centred_plain;
    /* … and lets the rows its bounds leave wait for the end of their list
     * where a filter has thinned the list out. (Without one the pass over the
     * copies is what the walk waits for, and exact distances in between cost
     * it nothing: 1M rows, a search 115 us in the order of the list, 124 us
     * with waiting, 134 us as int8; a filter that keeps a tenth: 39, 38, 47.) */
    const bool waits = centred && mode && mode->tests;
    bool estimated = false;
    uint32_t pend[IVF_BATCH], plain[IVF_BATCH];
    Waiting *wait = NULL; /* method centred */
    uint32_t nwait = 0, wait_room = 0;
    const ColTests *tests = mode ? mode->tests : NULL;
    enum { FIRST_LISTS = 4 };
    size_t read = 0; /* members of the lists that the annuli left, before the filter */
    bool told = most == 0;
    while (nord > 0) {
        if (st->rows_tested > cap_rows || (most && read > most)) return false;
        double kth = top.hn == k ? top.h[0] : INFINITY;
        if (nprobe > 0) { /* approximate: nprobe lists, more only while a filter kept fewer than k */
            if ((int)st->lists_scanned >= nprobe && top.hn == k) break;
        } else if (!estimated && top.hn == k && (st->rows_tested > some / 16 || (doubt && st->lists_scanned >= DOUBT_LISTS))) {
            /* many rows tested already: how many could still be closer?
             * A query far from every cluster (the bounds prune little) is
             * left to the parallel scan */
            estimated = true;
            if (tree) open_within(ix, qn, qq, kth, done, ord, &nord, a, &tree);
            /* (the annuli hold at most all the rows of these lists) */
            if (st->rows_tested + bound_rows(ix, ord, nord, kth) > some / 4 &&
                st->rows_tested + annulus_rows(ix, ord, nord, kth) > some / 4) {
                return false;
            }
        }
        if (!told && top.hn == k) {
            /* (the first list need not be the query's own: the k-th distance
             * may fall a good deal with the next ones) */
            told = read + left_within(ix, ord, nord, kth, most) <= most;
            if (!told && st->lists_scanned >= FIRST_LISTS) return false;
            if (told && mode->look) return true; /* (that was the question) */
        }
        /* slack for the float rounding of centroids, radii and copies */
        if (nprobe == 0 && ord[0].lb > kth + 1e-6 + 1e-6 * kth) break;
        IvfOrder cur = ivf_ord_pop(ord, &nord);
        if (cur.list < 0) {
            open_group(ix, -1 - cur.list, qn, qq, ord, &nord);
            continue;
        }
        IvfList *L = &ix->lists[cur.list];
        if (done) done[cur.list] = true;
        st->lists_scanned++;
        if (vq && !__atomic_load_n(&L->cok, __ATOMIC_ACQUIRE)) {
            if (ix->cset) cache_build_lock(ix->cset);
            if (!L->cok) ivf_list_copy(ix, L, vq->vc);
            if (ix->cset) cache_build_unlock(ix->cset);
        }
        /* only members whose distance to the centroid is within the k-th
         * (as an L2 distance of the index's vectors, with slack) of the
         * query's can be closer than it */
        uint32_t m0 = 0, m1 = L->n;
        if (top.hn == k) {
            double lo, hi;
            ivf_annulus(ix->l2, ix->flat, kth, cur.dlo, cur.dhi, &lo, &hi);
            uint32_t a0 = 0, b0 = L->n;
            while (a0 < b0) {
                uint32_t mid = (a0 + b0) / 2;
                if (L->r[mid] < lo) a0 = mid + 1;
                else b0 = mid;
            }
            m0 = a0;
            while (m1 > m0 && L->r[m1 - 1] > hi) m1--;
        }
        int np = 0, nq = 0;
        read += m1 - m0;
        if (most && mode->look) { /* (the rows themselves are not read: in many dimensions what leads from the query to
                                   * the centroid and from there to a row are nearly at right angles) */
            const double d = (cur.dlo + cur.dhi) / 2;
            for (uint32_t m = m0; m < m1; m++) {
                const double d2 = d * d + (double)L->r[m] * (double)L->r[m];
                ivf_top_add(&top, ix->l2 ? sqrt(d2) : d2 / 2, L->ent[m]);
            }
            continue;
        }
        /* the filter's terms on the column copies first (WHERE cat = 7 keeps
         * 1%: the others never get an int8 bound); sel: the members passing,
         * with CC_UNDECIDED where keep must still be asked */
        uint32_t nsel = m1 - m0, *sel = NULL;
        if (tests && nsel) {
            uint32_t *posm = arena_alloc_raw(a, sizeof(uint32_t) * (nsel + 1));
            sel = arena_alloc_raw(a, sizeof(uint32_t) * (nsel + 1));
            for (uint32_t i = 0; i < nsel; i++) posm[i] = slots_pos(&ix->slots, L->ent[m0 + i]);
            nsel = (uint32_t)colcache_pass(tests, posm, nsel, sel);
            st->rows_tested += nsel; /* (what costs: the terms are cheap) */
        }
        /* method centred: how much of the query lies along this list's
         * centroid (a product more: not for a few rows, which are bound as int8) */
        const bool central = vq && centred && nsel >= CENTRED_LEAST, waiting = central && waits;
        double along = 0, across = 0, slack = 0;
        if (central) ivf_centre_query(ix->cent + (size_t)cur.list * dims, L->clen, L->radius, qn, qq, dims, &along, &across, &slack);
        if (waiting && nsel > wait_room) {
            wait_room = nsel + nsel / 2 + 16;
            wait = arena_alloc_raw(a, sizeof *wait * wait_room);
        }
        for (uint32_t si = 0; si < nsel; si++) {
            const uint32_t m = sel ? m0 + (sel[si] & ~CC_UNDECIDED) : m0 + si;
            const bool asks = !sel || !tests->all || (sel[si] & CC_UNDECIDED);
            const uint32_t epos = L->ent[m];
            if (!sel) st->rows_tested++;
            if (vq) { /* the int8 bound first (the list's copy, read in sequence): most members never touch their row */
                const uint32_t ahead = sel ? (si + 8 < nsel ? m0 + (sel[si + 8] & ~CC_UNDECIDED) : m1) : m + 8;
                if (ahead < m1) { /* (the processor's own prefetching is slow to start on each list) */
                    const char *next = (const char *)L->cc + (size_t)ahead * dims;
                    for (uint32_t o = 0; o < dims; o += 64) __builtin_prefetch(next + o);
                    __builtin_prefetch(&L->crow[ahead]);
                }
                if (waiting) { /* every member's bound; those it leaves wait for the end of the list */
                    float lb, ub;
                    const CopyRow *cr = &L->crow[m];
                    VcRow r = {NULL, cr->inv, cr->err, cr->csum, cr->norm2};
                    vcache_bound_centred(vq, L->cc + (size_t)m * dims, &r, cr->t, along, across, slack, &lb, &ub);
                    if (top.hn == k && (double)lb > top.h[0]) continue;
                    __builtin_prefetch(&ix->ent[epos]);
                    wait[nwait++] = (Waiting){epos | (asks ? ASKS : 0), lb, isfinite(lb) ? lb + ub : -INFINITY};
                    continue;
                }
                if (top.hn == k) {
                    float lb, ub;
                    const CopyRow *cr = &L->crow[m];
                    VcRow r = {NULL, cr->inv, cr->err, cr->csum, cr->norm2};
                    if (central) {
                        vcache_bound_centred(vq, L->cc + (size_t)m * dims, &r, cr->t, along, across, slack, &lb, &ub);
                    } else {
                        if (parts) r.err = isfinite(cr->err) ? sqrtf(cr->err * cr->err + cr->t * cr->t) * (1 + 1e-6f) : INFINITY; /* (ab: what int8 has there) */
                        vcache_bound_copy(vq, L->cc + (size_t)m * dims, &r, &lb, &ub);
                    }
                    if ((double)lb > top.h[0]) continue; /* farther than the k-th, not even tied */
                }
                /* rows that pass wait in a small batch while their entry,
                 * row header and vector arrive (scattered rows: ~2.6k
                 * cycles each when read one after another) */
                __builtin_prefetch(&ix->ent[epos]);
                if (!asks) { /* (the terms decided it: keep is not asked) */
                    plain[nq++] = epos;
                    if (nq == IVF_BATCH) {
                        if (!top_rows(ix, col, q, dims, NULL, NULL, &top, plain, nq)) return false;
                        nq = 0;
                    }
                    continue;
                }
                pend[np++] = epos;
                if (np == IVF_BATCH) {
                    if (!top_rows(ix, col, q, dims, keep, ud, &top, pend, np)) return false;
                    np = 0;
                }
                continue;
            }
            if (m + 4 < m1) __builtin_prefetch(ix->ent[L->ent[m + 4]].row->vals[col].u.v);
            if (!top_rows(ix, col, q, dims, asks ? keep : NULL, ud, &top, &epos, 1)) return false;
        }
        if (nwait) { /* method centred: the exact distances of those left, nearest estimate first */
            nearest_first(wait, nwait, k < FIRST_MOST ? (uint32_t)k : FIRST_MOST);
            for (uint32_t i = 0; i < nwait; i++) {
                if (top.hn == k && (double)wait[i].lb > top.h[0]) continue;
                const uint32_t epos = wait[i].entry & ~ASKS;
                if (!(wait[i].entry & ASKS)) {
                    plain[nq++] = epos;
                    if (nq < IVF_BATCH) continue;
                    if (!top_rows(ix, col, q, dims, NULL, NULL, &top, plain, nq)) return false;
                    nq = 0;
                    continue;
                }
                pend[np++] = epos;
                if (np < IVF_BATCH) continue;
                if (!top_rows(ix, col, q, dims, keep, ud, &top, pend, np)) return false;
                np = 0;
            }
            nwait = 0;
        }
        if (np && !top_rows(ix, col, q, dims, keep, ud, &top, pend, np)) return false;
        if (nq && !top_rows(ix, col, q, dims, NULL, NULL, &top, plain, nq)) return false;
    }
    if (partial && top.hn < k) return false; /* (a filter kept too few in the candidate lists: scan) */
    if (tree) ivf_groups_used(ix->groups, IVF_GROUPS_EXACT, ix->nlist, ivf_tree_lists - scored0);
    return top_out(&top, a, pos, n);
}


bool ivf_search(Ivf *ix, const Table *t, int col, const float *q, uint32_t dims, size_t k, IvfKeep keep, void *ud,
                Arena *a, uint32_t **pos, size_t *n, IvfStats *st, const struct VcQuery *vq, const IvfMode *mode) {
    memset(st, 0, sizeof *st);
    ivf_sync(ix, t, col);
    const int nprobe = mode ? mode->nprobe : 0;
    const bool range = mode && mode->range;
    const bool est = ivf_estimates(ix, mode);
    st->nprobe = nprobe;
    if (est) st->miss = mode->miss * (double)k;
    if (ix->nodd || dims != ix->dims) return false; /* (an error, or a distance the bounds do not hold for) */
    const size_t some = ix->slots.live - ix->none.len;
    st->none = ix->none.len;
    st->nzero = ix->nzero;
    st->lists = (size_t)ix->nlist;
    *pos = NULL;
    *n = 0;
    if (k == 0 || (range && !(mode->within >= 0))) return true;
    /* the query as the index sees it */
    float *qn = arena_alloc_raw(a, sizeof(float) * (dims + 1));
    if (!ivf_query(ix->l2, q, dims, qn)) return false; /* every distance NULL */
    /* Below recall 1 with a filter whose terms decide alone: where the rows lie
     * in clusters, the lists that an exact search has to read are those that
     * the estimate reads, and the groups of lists find them for a tenth of
     * what estimates of all lists cost. So that comes first where nearly all
     * queries are like that (ivf_first_depth), as long as it reads no more
     * rows than some lists hold: a query for which the bounds prune little
     * says so with its first k rows. (1M x 384, us a search,
     * the estimate first / this: 1% kept 120 / 38, 4% 58 / 46, 10% 80 / 67,
     * half 167 / 126; without a filter the codes are quicker, 123 / 164.) */
    const size_t list = some / (size_t)ix->nlist + 1;
    if (est && mode->first) {
        if (exact_search(ix, col, q, qn, dims, k, keep, ud, a, pos, n, st, vq, mode, some, list * IVF_FIRST_LISTS)) {
            st->miss = 0;
            return true;
        }
        st->lists_scanned = st->rows_tested = 0;
        *pos = NULL;
        *n = 0;
    }
    if (est) {
        IvfTop top;
        ivf_top_init(&top, k, a);
        const long groups0 = ivf_tree_groups, lists0 = ivf_tree_lists;
        const bool ok = ivf_est_walk(ix, col, q, qn, ivf_dotf(qn, qn, dims), keep, ud, mode, &top, st);
        /* (went by groups, ivf_est_groups.c: did that save products?) */
        if (ix->groups && ivf_tree_groups != groups0) ivf_groups_used(ix->groups, IVF_GROUPS_EST, ix->nlist, ivf_tree_lists - lists0);
        if (!ok) return false;
        const double from2 = ix->l2 ? ivf_dotf(ix->from, ix->from, dims) : 0;
        if (!ix->l2 || top.hn < k || !ivf_est_blurred(ix->est, from2, 2 * (ivf_dotf(qn, qn, dims) + from2), top.h[0] * top.h[0])) {
            return top_out(&top, a, pos, n);
        }
        st->miss = 0; /* (exactly, then) */
    }
    /* (exactly with a filter: no further than all rows that it keeps would take) */
    size_t most = mode && mode->most > 0 ? list * (size_t)mode->most : 0;
    if (mode && !most && !nprobe && mode->tests && mode->tests->all) most = (size_t)(ivf_scan_ns(ix, mode) / ivf_lists_ns(ix, mode, 1)) + 1;
    return exact_search(ix, col, q, qn, dims, k, keep, ud, a, pos, n, st, vq, mode, some, most);
}
