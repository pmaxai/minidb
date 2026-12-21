/* Vector index method `ivf`: the exact clustered search (see ivf.h). */
#include "ivf_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "distance.h"
#include "util.h"

/* ---- search ---- */

/* ord[] as a min-heap on lb: lists are taken nearest bound first and
 * usually only a few are, so heapifying (O(n)) and popping beats sorting
 * all ~900 (qsort with a comparator call: ~80 µs, a quarter of a query). */
static void ord_down(IvfOrder *h, int n, int i) {
    IvfOrder x = h[i];
    for (;;) {
        int l = 2 * i + 1;
        if (l >= n) break;
        if (l + 1 < n && h[l + 1].lb < h[l].lb) l++;
        if (!(h[l].lb < x.lb)) break;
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
    if (l2) {
        memcpy(qn, q, sizeof(float) * dims);
        return true;
    }
    double ss = 0;
    for (uint32_t i = 0; i < dims; i++) ss += (double)q[i] * q[i];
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

typedef struct Cand {
    double d;
    uint32_t pos;
} Cand;

static int by_pos(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* Members of the lists ord[0..n) (any order) that the k-th distance kth
 * does not exclude (list bound and annulus). */
static size_t annulus_rows(const Ivf *ix, const IvfOrder *ord, int n, double kth) {
    size_t total = 0;
    for (int i = 0; i < n; i++) {
        if (ord[i].lb > kth + 1e-6 + 1e-6 * kth) continue;
        const IvfList *L = &ix->lists[ord[i].list];
        double kl2 = ivf_reach(ix->l2, kth, ord[i].dhi), lo = ord[i].dlo - kl2, hi = ord[i].dhi + kl2;
        uint32_t a0 = 0, b0 = L->n;
        while (a0 < b0) {
            uint32_t mid = (a0 + b0) / 2;
            if (L->r[mid] < lo) a0 = mid + 1;
            else b0 = mid;
        }
        uint32_t a1 = a0, b1 = L->n;
        while (a1 < b1) {
            uint32_t mid = (a1 + b1) / 2;
            if (L->r[mid] <= hi) a1 = mid + 1;
            else b1 = mid;
        }
        total += a1 - a0;
    }
    return total;
}

/* The k smallest distances so far (a max-heap: h[0] is the k-th once hn
 * == k) and every row that was not farther than h[0] when tested. */
typedef struct Top {
    double *h;
    size_t hn, k;
    Cand *cand;
    size_t nc, cap;
    Arena *a;
} Top;

static void top_add(Top *t, double d, uint32_t pos) {
    if (t->hn < t->k) {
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
        t->cand = arena_realloc(t->a, t->cand, sizeof(Cand) * t->cap, sizeof(Cand) * t->cap * 2);
        t->cap *= 2;
    }
    t->cand[t->nc++] = (Cand){d, pos};
}

/* Rows pend[0 .. np) (entry = position) through keep and their exact
 * distances into top. With several, their row headers and then their
 * vectors are prefetched first, so the misses overlap. */
static bool top_rows(const Ivf *ix, int col, const float *q, uint32_t dims, IvfKeep keep, void *ud, Top *top,
                     const uint32_t *pend, int np) {
    if (np > 1) {
        for (int i = 0; i < np; i++) __builtin_prefetch(ix->ent[pend[i]].row);
        for (int i = 0; i < np; i++) {
            const char *v = (const char *)ix->ent[pend[i]].row->vals[col].u.v;
            for (uint32_t o = 0; o < dims * 4; o += 64) __builtin_prefetch(v + o);
        }
    }
    for (int i = 0; i < np; i++) {
        const IvfEntry *e = &ix->ent[pend[i]];
        if (keep) {
            bool err = false;
            if (!keep(ud, e->pos, &err)) {
                if (err) return false;
                continue;
            }
        }
        Value v = e->row->vals[col];
        double d;
        if (ix->l2) {
            d = distance_l2(v.u.v, q, dims);
        } else if (!distance_cosine(v.u.v, q, dims, &d)) {
            return false;
        }
        top_add(top, d, e->pos);
    }
    return true;
}

/* The positions (ascending) of the rows within the k-th distance. */
static bool top_out(const Top *t, Arena *a, uint32_t **pos, size_t *n) {
    double kth = t->hn == t->k ? t->h[0] : INFINITY;
    uint32_t *out = arena_alloc_raw(a, sizeof(uint32_t) * (t->nc + 1));
    size_t no = 0;
    for (size_t i = 0; i < t->nc; i++) {
        if (t->cand[i].d <= kth) out[no++] = t->cand[i].pos;
    }
    qsort(out, no, sizeof *out, by_pos);
    *pos = out;
    *n = no;
    return true;
}

/* ---- method ivf_est below recall 1 ---- */

typedef struct EstWalk {
    const Ivf *ix;
    int col;
    const float *q;
    uint32_t dims;
    IvfKeep keep;
    void *ud;
    const struct VcQuery *vq;
    Top *top;
    uint32_t pend[IVF_BATCH]; /* rows whose exact distance is wanted */
    int np;
} EstWalk;

static bool est_flush(EstWalk *w) {
    int np = w->np;
    w->np = 0;
    return !np || top_rows(w->ix, w->col, w->q, w->dims, w->keep, w->ud, w->top, w->pend, np);
}

/* Entry e (its bound first, from the int8 copy). */
static bool est_row(EstWalk *w, uint32_t e) {
    if (w->vq && w->top->hn == w->top->k) {
        float lb, ub;
        vcache_bound(w->vq, e, &lb, &ub);
        if ((double)lb > w->top->h[0]) return true;
    }
    __builtin_prefetch(&w->ix->ent[e]);
    w->pend[w->np++] = e;
    return w->np < IVF_BATCH || est_flush(w);
}

/* The lists in the order of what may be in them, until few of the nearest
 * rows can be missing (ivf_est.c); in each, the rows whose 1-bit code
 * (ivf_bits.h) does not say they are farther than the k-th so far. False:
 * a scan is the better way, or a filter failed. */
static bool est_walk(Ivf *ix, int col, const float *q, const float *qn, const uint16_t *qb, double qq, const float *qc,
                     IvfKeep keep, void *ud, const struct VcQuery *vq, const IvfMode *mode, Top *top, IvfStats *st,
                     Arena *a) {
    enum { CHUNK = 64, AHEAD = 12 };
    IvfEstQuery e;
    ivf_est_begin(&e, ix, qn, qb, qq, qc, top->k, mode, a);
    IvfOrder *ord = arena_alloc_raw(a, sizeof(IvfOrder) * (size_t)(ix->nlist + 1));
    int nord = 0;
    for (int c = 0; c < ix->nlist; c++) {
        if (ix->lists[c].n) ord[nord++] = (IvfOrder){ivf_est_key(&e, c), 0, 0, c};
    }
    ivf_ord_heapify(ord, nord);
    BitQuery bq;
    if (ix->stride) bits_query(&bq, qn, ix->dims, a);
    double errs = ivf_est_errors(&e);
    EstWalk w = {ix, col, q, ix->dims, keep, ud, vq, top, {0}, 0};
    size_t look = 1; /* lists to read before the next look at whether that is enough */
    while (nord > 0) {
        double kth = top->hn == top->k ? top->h[0] : INFINITY, D = ix->l2 ? kth * kth : 2 * kth;
        if (top->hn == top->k && st->lists_scanned >= look) {
            if (ivf_est_enough(&e, ord, nord, D)) break;
            if (st->lists_scanned >= 4 && look < 6 && ivf_est_rows(&e, D) > ix->nent / 4) return false;
            look = st->lists_scanned + 1 + st->lists_scanned / 8;
        }
        IvfOrder cur = ivf_ord_pop(ord, &nord);
        const IvfList *L = &ix->lists[cur.list];
        ivf_est_read(&e, cur.list);
        st->lists_scanned++;
        st->rows_tested += L->n;
        double d2 = qq + ix->cnorm[cur.list] - 2.0 * qc[cur.list];
        float base = (float)(qq / 2 - qc[cur.list]);
        float slack = ix->stride ? (float)(errs * sqrt((d2 > 0 ? d2 : 0) + bq.round2)) : 0;
        for (uint32_t m = 0; m < L->n; m += CHUNK) {
            uint32_t pick[CHUNK], n = L->n - m < CHUNK ? L->n - m : CHUNK, np = n;
            if (ix->stride && top->hn == top->k) {
                float lim = (float)((ix->l2 ? top->h[0] * top->h[0] / 2 : top->h[0]) * (1 + 1e-6) + 1e-7);
                np = bits_scan(&bq, L->bits + (size_t)m * ix->stride, n, base, slack, lim, pick);
            } else {
                for (uint32_t i = 0; i < n; i++) pick[i] = i;
            }
            for (uint32_t i = 0; i < np; i++) {
                if (vq && i + AHEAD < np) vcache_prefetch(vq->vc, L->ent[m + pick[i + AHEAD]]);
                if (!est_row(&w, L->ent[m + pick[i]])) return false;
            }
        }
        if (!est_flush(&w)) return false;
    }
    return top->hn == top->k || !nord;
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

void ivf_center_d2(const Ivf *ix, const float *qn, Arena *a, double *d2) {
    float *qc = arena_alloc_raw(a, sizeof(float) * (size_t)(ix->nlist + 4));
    ivf_center_dots(ix, qn, a, qc, NULL, NULL);
    double qq = ivf_dotf(qn, qn, ix->dims);
    for (int c = 0; c < ix->nlist; c++) d2[c] = qq + ix->cnorm[c] - 2.0 * qc[c];
}

bool ivf_search(Ivf *ix, const Table *t, int col, const float *q, uint32_t dims, size_t k, IvfKeep keep, void *ud,
                Arena *a, uint32_t **pos, size_t *n, IvfStats *st, const struct VcQuery *vq, const IvfMode *mode) {
    memset(st, 0, sizeof *st);
    ivf_sync(ix, t, col);
    const int nprobe = mode ? mode->nprobe : 0;
    const bool est = mode && mode->miss > 0 && mode->share > 0 && ix->est;
    st->nprobe = nprobe;
    if (est) st->miss = mode->miss * (double)k;
    if (ix->nbad || dims != ix->dims) return false; /* NULL distances sort first: scan */
    st->lists = (size_t)ix->nlist;
    *pos = NULL;
    *n = 0;
    if (k == 0) return true;
    /* the query as the index sees it */
    float *qn = arena_alloc_raw(a, sizeof(float) * (dims + 1));
    if (!ivf_query(ix->l2, q, dims, qn)) return false; /* every distance NULL */
    IvfOrder *ord = arena_alloc_raw(a, sizeof(IvfOrder) * (size_t)(ix->nlist + 1));
    int nord = ix->nlist;
    int *plist;
    double *pd2;
    int npc = nprobe > 0 ? ivf_probe_lists(ix, qn, a, &plist, &pd2) : -1;
    bool partial = false; /* not every list is a candidate */
    if (npc >= 0) { /* approximate: only the lists of the nearest coarse groups, nearest centroid first */
        for (int i = 0; i < npc; i++) {
            double d = sqrt(pd2[i] > 0 ? pd2[i] : 0);
            ord[i] = (IvfOrder){pd2[i], d - 1e-3, d + 1e-3, plist[i]};
        }
        nord = npc;
        partial = npc < ix->nlist;
        goto walk;
    }
    double qq = ivf_dotf(qn, qn, dims);
    float *qc = arena_alloc_raw(a, sizeof(float) * (size_t)(ix->nlist + 4));
    /* qc[c] within qerr[c] of q·c (0 for the f32 products: their rounding
     * is in the slack below) */
    double eq = 0, nqb = 0;
    const uint16_t *qb = ivf_center_dots(ix, qn, a, qc, &eq, &nqb);
    if (est) {
        Top top = {arena_alloc_raw(a, sizeof(double) * (k + 1)), 0, k, NULL, 0, 64, a};
        top.cand = arena_alloc_raw(a, sizeof(Cand) * top.cap);
        return est_walk(ix, col, q, qn, qb, qq, qc, keep, ud, vq, mode, &top, st, a) && top_out(&top, a, pos, n);
    }
    for (int c = 0; c < ix->nlist; c++) {
        /* |q − c|² = |q|² + |c|² − 2 q·c (float dot products; slack below);
         * bf16: q·c = q̃·c̃ + (q − q̃)·c + q̃·(c − c̃), so |q·c − q̃·c̃| ≤
         * |q − q̃||c| + |q̃||c − c̃| (Cauchy–Schwarz), plus the f32 sums'
         * rounding of q̃·c̃ (< 64 · 2^-24 · |q̃||c̃|) */
        double err = 0;
        if (ix->cent16) {
            double nc = sqrt((double)ix->cnorm[c]) * (1 + 1e-6);
            err = eq * nc + nqb * ix->cerr[c] + 4e-6 * nqb * (nc + ix->cerr[c]);
        }
        double e = 2.0 * err + ivf_d2_error(qq, ix->cnorm[c]), d2 = qq + ix->cnorm[c] - 2.0 * qc[c];
        double d2lo = d2 - e, d2hi = d2 + e;
        double dlo = sqrt(d2lo > 0 ? d2lo : 0), dhi = sqrt(d2hi > 0 ? d2hi : 0);
        double lb = dlo - ix->lists[c].radius * (1 + 1e-6) - 1e-4;
        if (lb < 0) lb = 0;
        /* as a distance of the metric: cosine = |x̂ − q̂|² / 2; approximate:
         * nearest centroid first (the order ivf_calibrate measured) */
        double key = nprobe > 0 ? qq + ix->cnorm[c] - 2.0 * qc[c] : ix->l2 ? lb : lb * lb / 2;
        ord[c] = (IvfOrder){key, dlo, dhi, c};
    }
walk:
    ivf_ord_heapify(ord, nord);
    /* Before reading any row: each list's k members nearest its centroid
     * are within dqc + r[k−1] of the query, so the k-th distance is at
     * most the smallest such sum; if even the rows that bound leaves
     * (annuli) are many, the query is far from every cluster: scan. */
    if (!keep && !nprobe) {
        double u = INFINITY;
        for (int c = 0; c < ix->nlist; c++) {
            const IvfList *L = &ix->lists[ord[c].list];
            if (L->n >= k && ord[c].dhi + L->r[k - 1] < u) u = ord[c].dhi + L->r[k - 1];
        }
        if (u < INFINITY && annulus_rows(ix, ord, ix->nlist, ix->l2 ? u : u * u / 2) > ix->nent / 4) {
            return false;
        }
    }
    Top top = {arena_alloc_raw(a, sizeof(double) * (k + 1)), 0, k, NULL, 0, 64, a};
    top.cand = arena_alloc_raw(a, sizeof(Cand) * top.cap);
    size_t cap_rows = ix->nent * 2 / 5; /* past this a parallel scan is faster */
    bool estimated = false;
    uint32_t pend[IVF_BATCH];
    while (nord > 0) {
        if (st->rows_tested > cap_rows) return false;
        double kth = top.hn == k ? top.h[0] : INFINITY;
        if (nprobe > 0) { /* approximate: nprobe lists, more only while a filter kept fewer than k */
            if ((int)st->lists_scanned >= nprobe && top.hn == k) break;
        } else if (!estimated && top.hn == k && st->rows_tested > ix->nent / 16) {
            /* many rows tested already: how many could still be closer?
             * A query far from every cluster (the bounds prune little) is
             * left to the parallel scan */
            estimated = true;
            if (st->rows_tested + annulus_rows(ix, ord, nord, kth) > ix->nent / 4) return false;
        }
        /* slack for the float rounding of centroids, radii and copies */
        if (nprobe == 0 && ord[0].lb > kth + 1e-6 + 1e-6 * kth) break;
        IvfOrder cur = ivf_ord_pop(ord, &nord);
        IvfList *L = &ix->lists[cur.list];
        st->lists_scanned++;
        if (vq && !__atomic_load_n(&L->cok, __ATOMIC_ACQUIRE)) {
            if (ix->cset) cache_build_lock(ix->cset);
            if (!L->cok) ivf_list_copy(L, vq->vc, dims);
            if (ix->cset) cache_build_unlock(ix->cset);
        }
        /* only members whose distance to the centroid is within the k-th
         * (as an L2 distance of the index's vectors, with slack) of the
         * query's can be closer than it */
        uint32_t m0 = 0, m1 = L->n;
        if (top.hn == k) {
            double kl2 = ivf_reach(ix->l2, kth, cur.dhi);
            double lo = cur.dlo - kl2, hi = cur.dhi + kl2;
            uint32_t a0 = 0, b0 = L->n;
            while (a0 < b0) {
                uint32_t mid = (a0 + b0) / 2;
                if (L->r[mid] < lo) a0 = mid + 1;
                else b0 = mid;
            }
            m0 = a0;
            while (m1 > m0 && L->r[m1 - 1] > hi) m1--;
        }
        int np = 0;
        for (uint32_t m = m0; m < m1; m++) {
            /* entry e is row position e (ent[e].pos == e, ivf_sync): the
             * bound needs no read of ent, a miss per member otherwise */
            uint32_t epos = L->ent[m];
            st->rows_tested++;
            if (vq) { /* the int8 bound first (the list's copy, read in sequence): most members never touch their row */
                if (top.hn == k) {
                    float lb, ub;
                    const CopyRow *cr = &L->crow[m];
                    VcRow r = {NULL, cr->inv, cr->err, cr->csum, cr->norm2};
                    vcache_bound_copy(vq, L->cc + (size_t)m * dims, &r, &lb, &ub);
                    if ((double)lb > top.h[0]) continue; /* farther than the k-th, not even tied */
                }
                /* rows that pass wait in a small batch while their entry,
                 * row header and vector arrive (scattered rows: ~2.6k
                 * cycles each when read one after another) */
                __builtin_prefetch(&ix->ent[epos]);
                pend[np++] = epos;
                if (np == IVF_BATCH) {
                    if (!top_rows(ix, col, q, dims, keep, ud, &top, pend, np)) return false;
                    np = 0;
                }
                continue;
            }
            if (m + 4 < m1) __builtin_prefetch(ix->ent[L->ent[m + 4]].row->vals[col].u.v);
            if (!top_rows(ix, col, q, dims, keep, ud, &top, &epos, 1)) return false;
        }
        if (np && !top_rows(ix, col, q, dims, keep, ud, &top, pend, np)) return false;
    }
    if (partial && top.hn < k) return false; /* (a filter kept too few in the candidate lists: scan) */
    return top_out(&top, a, pos, n);
}

