/* Vector index method `ivf`: the exact clustered search (see ivf.h). */
#include "ivf_int.h"
#include "bert_pool.h"
#include "colcache.h"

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

void ivf_top_init(IvfTop *t, size_t k, Arena *a) {
    *t = (IvfTop){arena_alloc_raw(a, sizeof(double) * (k + 1)), 0, k, NULL, 0, 64, a};
    t->cand = arena_alloc_raw(a, sizeof(IvfCand) * t->cap);
}

void ivf_top_add(IvfTop *t, double d, uint32_t pos) {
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
        if (t->a) t->cand = arena_realloc(t->a, t->cand, sizeof(IvfCand) * t->cap, sizeof(IvfCand) * t->cap * 2);
        else t->cand = xrealloc(t->cand, sizeof(IvfCand) * t->cap * 2); /* (a helper thread's) */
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
static bool top_rows(const Ivf *ix, int col, const float *q, uint32_t dims, IvfKeep keep, void *ud, IvfTop *top,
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
    qsort(out, no, sizeof *out, by_pos);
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

/* ---- the exact walk on two cores (exploration, MINIDB_PAR) ----
 * Without a filter: the caller and a helper (bert_pool.h) each pop the
 * next list (nearest bound first) and keep their own k nearest; members
 * are cut with the least of the two k-th distances (at least the k-th of
 * all, so nothing nearer is lost) and the walk stops when the next list's
 * bound is beyond it, as alone. The two answers merge at the end. */
typedef struct ExactPar {
    const Ivf *ix;
    int col;
    const float *q;
    uint32_t dims;
    const struct VcQuery *vq;
    IvfOrder *ord;
    int nord;
    size_t k, cap_rows, live;
    atomic_flag lock;
    bool done, give_up, estimated;
    size_t lists;
    _Atomic size_t tested;
    _Atomic double kbest;
    IvfTop top[2];
    Parts parts;
} ExactPar;

static double kth_now(const IvfTop *t, _Atomic double *share) {
    double mine = t->hn == t->k ? t->h[0] : INFINITY, s = atomic_load_explicit(share, memory_order_relaxed);
    return mine < s ? mine : s;
}

static void share_least(_Atomic double *x, double v) {
    double cur = atomic_load_explicit(x, memory_order_relaxed);
    while (v < cur && !atomic_compare_exchange_weak_explicit(x, &cur, v, memory_order_relaxed, memory_order_relaxed)) {
    }
}

/* One list's members into top (no filter, the int8 copies' bounds first). */
static bool exact_list(ExactPar *xp, IvfTop *top, IvfOrder cur) {
    const Ivf *ix = xp->ix;
    const uint32_t dims = xp->dims;
    IvfList *L = &ix->lists[cur.list];
    /* the list's int8 copy: made by the caller only (it may hold the build
     * lock already, which is recursive for it alone); without it a helper
     * takes every member's exact distance */
    bool copy = __atomic_load_n(&L->cok, __ATOMIC_ACQUIRE);
    if (!copy && !pool_me) {
        if (ix->cset) cache_build_lock(ix->cset);
        if (!L->cok) ivf_list_copy((Ivf *)ix, L, xp->vq->vc);
        if (ix->cset) cache_build_unlock(ix->cset);
        copy = true;
    }
    double kth = kth_now(top, &xp->kbest);
    uint32_t m0 = 0, m1 = L->n;
    if (kth < INFINITY) {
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
    atomic_fetch_add_explicit(&xp->tested, m1 - m0, memory_order_relaxed);
    uint32_t plain[IVF_BATCH];
    int nq = 0;
    for (uint32_t m = m0; m < m1; m++) {
        const uint32_t ahead = m + 8;
        if (copy && ahead < m1) {
            const char *next = (const char *)L->cc + (size_t)ahead * dims;
            for (uint32_t o = 0; o < dims; o += 64) __builtin_prefetch(next + o);
            __builtin_prefetch(&L->crow[ahead]);
        }
        if (copy && kth < INFINITY) {
            float lb, ub;
            const CopyRow *cr = &L->crow[m];
            VcRow r = {NULL, cr->inv, cr->err, cr->csum, cr->norm2};
            vcache_bound_copy(xp->vq, L->cc + (size_t)m * dims, &r, &lb, &ub);
            if ((double)lb > kth) continue;
        }
        const uint32_t epos = L->ent[m];
        __builtin_prefetch(&ix->ent[epos]);
        plain[nq++] = epos;
        if (nq == IVF_BATCH) {
            if (!top_rows(ix, xp->col, xp->q, dims, NULL, NULL, top, plain, nq)) return false;
            nq = 0;
            if (top->hn == top->k) share_least(&xp->kbest, top->h[0]);
            kth = kth_now(top, &xp->kbest);
        }
    }
    if (nq && !top_rows(ix, xp->col, xp->q, dims, NULL, NULL, top, plain, nq)) return false;
    if (top->hn == top->k) share_least(&xp->kbest, top->h[0]);
    return true;
}

static void exact_lanes(void *arg) {
    ExactPar *xp = arg;
    int tried = 0, me = part_take(&xp->parts, &tried);
    if (me < 0) return;
    IvfTop *top = &xp->top[me];
    for (;;) {
        while (atomic_flag_test_and_set_explicit(&xp->lock, memory_order_acquire)) {
#if defined(__x86_64__) || defined(__i386__)
            __builtin_ia32_pause();
#endif
        }
        bool have = false;
        IvfOrder cur;
        if (!xp->done) {
            const double kth = atomic_load_explicit(&xp->kbest, memory_order_relaxed);
            const size_t tested = atomic_load_explicit(&xp->tested, memory_order_relaxed);
            if (tested > xp->cap_rows) xp->done = xp->give_up = true;
            else if (!xp->estimated && kth < INFINITY && tested > xp->live / 16) {
                xp->estimated = true;
                if (tested + annulus_rows(xp->ix, xp->ord, xp->nord, kth) > xp->live / 4) xp->done = xp->give_up = true;
            }
            if (!xp->done && (xp->nord == 0 || xp->ord[0].lb > kth + 1e-6 + 1e-6 * kth)) xp->done = true;
            if (!xp->done) {
                cur = ivf_ord_pop(xp->ord, &xp->nord);
                xp->lists++;
                have = true;
            }
        }
        atomic_flag_clear_explicit(&xp->lock, memory_order_release);
        if (!have) return;
        if (!exact_list(xp, top, cur)) { /* (a row without its vector: give the search up) */
            while (atomic_flag_test_and_set_explicit(&xp->lock, memory_order_acquire)) {
            }
            xp->done = xp->give_up = true;
            atomic_flag_clear_explicit(&xp->lock, memory_order_release);
            return;
        }
    }
}

/* -1: not on two cores; 0: give up (scan); 1: the answer in *top. */
static int exact_par(const Ivf *ix, int col, const float *q, uint32_t dims, size_t k, const struct VcQuery *vq,
                     IvfOrder *ord, int nord, IvfTop *top, IvfStats *st, Arena *a) {
    static int mode = -1;
    if (mode < 0) mode = getenv("MINIDB_PAR") ? atoi(getenv("MINIDB_PAR")) : 1;
    extern int ivf_dots_serial;
    if (!mode || (mode == 2 && ivf_dots_serial) || pool_me || pool_nosplit || !pool_ready() || pool_threads() < 2) return -1;
    ExactPar *xp = arena_alloc(a, sizeof *xp);
    *xp = (ExactPar){.ix = ix, .col = col, .q = q, .dims = dims, .vq = vq, .ord = ord, .nord = nord, .k = k,
                     .cap_rows = ix->slots.live * 2 / 5, .live = ix->slots.live, .lock = ATOMIC_FLAG_INIT,
                     .parts = {.n = 2}};
    atomic_init(&xp->tested, 0);
    atomic_init(&xp->kbest, INFINITY);
    for (int l = 0; l < 2; l++) {
        xp->top[l] = (IvfTop){arena_alloc_raw(a, sizeof(double) * (k + 1)), 0, k, xmalloc(sizeof(IvfCand) * 64), 0, 64, NULL};
    }
    bool ran = pool_try_run(exact_lanes, xp);
    int r = !ran ? -1 : xp->give_up ? 0 : 1;
    if (r == 1) {
        st->lists_scanned += xp->lists;
        st->rows_tested += atomic_load(&xp->tested);
        for (int l = 0; l < 2; l++) {
            const IvfTop *t = &xp->top[l];
            const double kth = t->hn == t->k ? t->h[0] : INFINITY;
            for (size_t i = 0; i < t->nc; i++) {
                if (t->cand[i].d <= kth) ivf_top_add(top, t->cand[i].d, t->cand[i].pos);
            }
        }
    }
    free(xp->top[0].cand), free(xp->top[1].cand);
    return r;
}

bool ivf_search(Ivf *ix, const Table *t, int col, const float *q, uint32_t dims, size_t k, IvfKeep keep, void *ud,
                Arena *a, uint32_t **pos, size_t *n, IvfStats *st, const struct VcQuery *vq, const IvfMode *mode) {
    memset(st, 0, sizeof *st);
    ivf_sync(ix, t, col);
    const int nprobe = mode ? mode->nprobe : 0;
    const bool est = ivf_estimates(ix, mode);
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
    if (est) {
        IvfTop top;
        ivf_top_init(&top, k, a);
        return ivf_est_walk(ix, col, q, qn, ivf_dotf(qn, qn, dims), keep, ud, mode, &top, st) && top_out(&top, a, pos, n);
    }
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
    const float *cerr;
    ivf_center_bounds(ix, qn, a, qc, &eq, &nqb, &cerr);
    for (int c = 0; c < ix->nlist; c++) {
        /* |q − c|² = |q|² + |c|² − 2 q·c (float dot products; slack below);
         * bf16: q·c = q̃·c̃ + (q − q̃)·c + q̃·(c − c̃), so |q·c − q̃·c̃| ≤
         * |q − q̃||c| + |q̃||c − c̃| (Cauchy–Schwarz), plus the f32 sums'
         * rounding of q̃·c̃ (< 64 · 2^-24 · |q̃||c̃|) */
        double err = 0;
        if (cerr) { /* (8 bits: the products of integers are exact; the scaling rounds) */
            double nc = sqrt((double)ix->cnorm[c]) * (1 + 1e-6);
            err = eq * nc + nqb * cerr[c] + 4e-6 * nqb * (nc + cerr[c]);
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
        if (u < INFINITY && annulus_rows(ix, ord, ix->nlist, ix->l2 ? u : u * u / 2) > ix->slots.live / 4) {
            return false;
        }
    }
    IvfTop top;
    ivf_top_init(&top, k, a);
    if (!keep && vq && !nprobe && !(mode && mode->tests)) {
        int r = exact_par(ix, col, q, dims, k, vq, ord, nord, &top, st, a);
        if (r == 0) return false;
        if (r > 0) return top_out(&top, a, pos, n);
    }
    size_t cap_rows = ix->slots.live * 2 / 5; /* past this a parallel scan is faster */
    bool estimated = false;
    uint32_t pend[IVF_BATCH], plain[IVF_BATCH];
    const ColTests *tests = mode ? mode->tests : NULL;
    while (nord > 0) {
        if (st->rows_tested > cap_rows) return false;
        double kth = top.hn == k ? top.h[0] : INFINITY;
        if (nprobe > 0) { /* approximate: nprobe lists, more only while a filter kept fewer than k */
            if ((int)st->lists_scanned >= nprobe && top.hn == k) break;
        } else if (!estimated && top.hn == k && st->rows_tested > ix->slots.live / 16) {
            /* many rows tested already: how many could still be closer?
             * A query far from every cluster (the bounds prune little) is
             * left to the parallel scan */
            estimated = true;
            if (st->rows_tested + annulus_rows(ix, ord, nord, kth) > ix->slots.live / 4) return false;
        }
        /* slack for the float rounding of centroids, radii and copies */
        if (nprobe == 0 && ord[0].lb > kth + 1e-6 + 1e-6 * kth) break;
        IvfOrder cur = ivf_ord_pop(ord, &nord);
        IvfList *L = &ix->lists[cur.list];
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
        int np = 0, nq = 0;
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
        if (np && !top_rows(ix, col, q, dims, keep, ud, &top, pend, np)) return false;
        if (nq && !top_rows(ix, col, q, dims, NULL, NULL, &top, plain, nq)) return false;
    }
    if (partial && top.hn < k) return false; /* (a filter kept too few in the candidate lists: scan) */
    return top_out(&top, a, pos, n);
}

