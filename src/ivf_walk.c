/* The search of method ivf_est below recall 1: lists in the order of what
 * may be in them, until few of the nearest rows can be missing
 * (ivf_est.c); in each, the rows whose short codes (ivf_bits.h) do not say
 * they are farther than the k-th so far get their exact distance. */
#include "ivf_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "cacheset.h"
#include "colcache.h"

enum { BATCH = 4 }; /* rows read together: their misses overlap */
/* A filter that keeps less: its terms first, then both codes of the rows
 * left. (The scan by tables for these too, at 1M rows: 20% slower where 4%
 * of the rows pass, 9% slower at 10%, 6% faster at 20%.) */
#define FEW_SHARE 0.25

/* Counts for MINIDB_VTIME (per thread; read and reset by vindex.c). */
_Thread_local long ivf_walk_refined, ivf_walk_exact;

typedef struct Walk {
    const Ivf *ix;
    int col;
    const float *q;
    IvfKeep keep;
    void *ud;
    IvfTop *top;
    const IvfEntry *wait[BATCH]; /* rows whose exact distance is wanted */
    bool ask[BATCH];             /* whether keep has to be asked */
    int nwait;
} Walk;

static uint32_t pos_of(const Walk *w, const IvfEntry *e) { return slots_pos(&w->ix->slots, (uint32_t)(e - w->ix->ent)); }

static bool flush(Walk *w) {
    int n = w->nwait, m = 0;
    ivf_walk_exact += n;
    w->nwait = 0;
    for (int i = 0; i < n; i++) __builtin_prefetch(w->wait[i]->row);
    for (int i = 0; i < n; i++) {
        bool err = false;
        if (!w->ask[i] || w->keep(w->ud, pos_of(w, w->wait[i]), &err)) w->wait[m++] = w->wait[i];
        else if (err) return false;
    }
    n = m;
    if (n > 1) {
        for (int i = 0; i < n; i++) {
            const char *v = (const char *)w->wait[i]->row->vals[w->col].u.v;
            for (uint32_t o = 0; o < w->ix->dims * 4; o += 64) __builtin_prefetch(v + o);
        }
    }
    for (int i = 0; i < n; i++) {
        double d;
        if (!ivf_exact(w->ix, w->wait[i], w->col, w->q, &d)) return false;
        ivf_top_add(w->top, d, pos_of(w, w->wait[i]));
    }
    return true;
}

static bool want(Walk *w, uint32_t entry, bool ask) {
    const IvfEntry *e = &w->ix->ent[entry];
    __builtin_prefetch(e);
    w->ask[w->nwait] = ask;
    w->wait[w->nwait++] = e;
    return w->nwait < BATCH || flush(w);
}

/* Half the squared distance of the k-th row so far. */
static float limit(const Walk *w) {
    const IvfTop *t = w->top;
    if (t->hn < t->k) return INFINITY;
    return (float)(w->ix->l2 ? t->h[0] * t->h[0] / 2 : t->h[0]);
}

/* A query against one list. */
typedef struct ListView {
    float base, slack, slack2; /* see ivf_bits.h */
    const uint8_t *codes, *codes2;
    const uint8_t *cols; /* the first codes by columns, for the scan by tables (NULL: by planes) */
    const uint32_t *ent;
    const RowSlots *slots; /* for the entries' positions (NULL: the same) */
    uint32_t n;
} ListView;

/* Candidates: member numbers (with CC_UNDECIDED: keep has to be asked),
 * estimates of half their squared distances and the least these may be. */
typedef struct Cands {
    uint32_t *pick;
    float *est, *low;
    uint32_t n;
} Cands;

/* The rounding of the numbers themselves in the estimates of L's rows: rr
 * and cc are the squared lengths of the query and L's centre from ix->from.
 * (It counts where a few numbers are far larger than the distances: some
 * 1e6, the others about 1.) */
static float rounding(const IvfList *L, double rr, double cc, double qq) {
    const double far = sqrt(cc) + L->radius; /* (of any of its rows) */
    return (float)(ivf_d2_error(rr, far * far) + 1e-7 * (qq + 1));
}

static float refine(const Ivf *ix, const BitQuery *bq, const ListView *v, uint32_t m, float *low) {
    ivf_walk_refined++;
    float err, d = bits_refine(bq, v->codes + (size_t)m * ix->stride, v->codes2 + (size_t)m * ix->stride2, v->base, &err);
    *low = d - v->slack2 * err;
    return d;
}

/* The members of v that pass the tests and may be within lim. fine: their
 * estimates are from both codes already. */
static void candidates(const Ivf *ix, const BitQuery *bq, const ListView *v, const ColTests *tests, bool few, float lim,
                       uint32_t *tmp, Cands *c, bool *fine) {
    enum { AHEAD = 6 };
    *fine = tests && few;
    if (!*fine) {
        c->n = v->cols ? bits_scan_cols(bq, v->cols, v->n, v->base, v->slack, lim, c->pick, c->est, c->low)
                       : bits_scan(bq, v->codes, v->n, v->base, v->slack, lim, c->pick, c->est, c->low);
        if (!tests) return;
        /* the filter's terms for those left */
        for (uint32_t i = 0; i < c->n; i++) tmp[i] = v->ent[c->pick[i]];
        for (uint32_t i = 0; v->slots && i < c->n; i++) tmp[i] = slots_pos(v->slots, tmp[i]);
        uint32_t *pass = tmp + v->n;
        uint32_t n = (uint32_t)colcache_pass(tests, tmp, c->n, pass);
        for (uint32_t i = 0; i < n; i++) {
            uint32_t at = pass[i] & ~CC_UNDECIDED;
            c->pick[i] = c->pick[at] | (pass[i] & CC_UNDECIDED);
            c->est[i] = c->est[at], c->low[i] = c->low[at];
        }
        c->n = n;
        return;
    }
    /* few rows pass: the terms first, then both codes at once */
    const uint32_t *pos = v->ent;
    if (v->slots) {
        for (uint32_t i = 0; i < v->n; i++) tmp[i] = slots_pos(v->slots, v->ent[i]);
        pos = tmp;
    }
    uint32_t n = (uint32_t)colcache_pass(tests, pos, v->n, c->pick), o = 0;
    for (uint32_t i = 0; i < n; i++) {
        if (i + AHEAD < n) {
            size_t next = c->pick[i + AHEAD] & ~CC_UNDECIDED;
            __builtin_prefetch(v->codes + next * ix->stride);
            __builtin_prefetch(v->codes2 + next * ix->stride2);
            __builtin_prefetch(v->codes2 + next * ix->stride2 + 64);
        }
        c->est[o] = refine(ix, bq, v, c->pick[i] & ~CC_UNDECIDED, &c->low[o]);
        c->pick[o] = c->pick[i];
        o += c->low[o] <= lim;
    }
    c->n = o;
}

/* Nanoseconds that the search takes for `rows` tested by the filter's terms
 * (those that pass are looked at, one after the other as the lists have them),
 * and that it takes to test all and look at all that pass (side by side, on
 * all cores). */
double ivf_lists_ns(const Ivf *ix, const IvfMode *mode, double rows) { return rows * (8 + mode->share * (30 + 0.18 * ix->dims)); }
double ivf_scan_ns(const Ivf *ix, const IvfMode *mode) { return (double)(ix->slots.live - ix->none.len) * (0.1 + mode->share * (10 + 0.13 * ix->dims)); }

/* Whether reading all rows the filter keeps is quicker than this search is
 * likely to be; the k-th nearest is within D (squared). */
static bool scan_better(const Ivf *ix, IvfEstQuery *e, const IvfMode *mode, bool tests, double D) {
    const double rows = (double)ivf_est_rows(e, D);
    return tests ? ivf_lists_ns(ix, mode, rows) > ivf_scan_ns(ix, mode) : rows > (double)(ix->slots.live - ix->none.len) / 4;
}

/* The nearest rows that pass are not where the filter's share promised them,
 * and this has taken as long as all would (half of that if there are not
 * even k). */
static bool far_fewer(const Ivf *ix, const IvfMode *mode, bool tests, size_t tested, size_t k, size_t have) {
    enum { TIMES = 6, LEAST = 8 };
    return tests && mode->share < FEW_SHARE && (double)tested * mode->share > (double)(k * TIMES + LEAST) && ivf_lists_ns(ix, mode, (double)tested) * (have < k ? 2 : 1) > ivf_scan_ns(ix, mode);
}

static bool rank_walk(const Ivf *ix, int col, const float *q, const float *qn, double qq, IvfKeep keep, void *ud,
                      const IvfMode *mode, IvfTop *top, IvfStats *st);

/* Whether this search scans the first codes by tables (ivf_bits.h): the
 * query's tables are made at its first list. */
bool ivf_by_tables(const Ivf *ix) {
    return ix->stride && ivf_scan_mode() != 1 && !ivf_scan_planes && bits_cols_have(ix->dims);
}

/* Whether a filter keeps so few rows that its terms come first and the
 * rows left get both codes at once (candidates), with no scan. */
static bool few_pass(const IvfMode *mode, const ColTests *tests) { return tests && mode->share < FEW_SHARE; }

/* List L's columns, made now if they are not there or its members changed. */
static const uint8_t *columns(const Ivf *ix, IvfList *L) {
    if (!__atomic_load_n(&L->colsok, __ATOMIC_ACQUIRE)) {
        if (ix->cset) cache_build_lock(ix->cset);
        if (!L->colsok) ivf_list_cols(ix, L);
        if (ix->cset) cache_build_unlock(ix->cset);
    }
    return L->cols;
}

bool ivf_est_walk(const Ivf *ix, int col, const float *q, const float *qn, double qq, IvfKeep keep, void *ud,
                  const IvfMode *mode, IvfTop *top, IvfStats *st) {
    enum { PART = 2048, AHEAD = 8 };
    /* method ivf_rank: when the filter's terms decide alone (rows keep
     * would turn down must not take the places of the ranked ones) */
    if (mode->rank > 0 && mode->slack > 0 && mode->slack < 1 && ix->stride && !(keep && !(mode->tests && mode->tests->all)))
        return rank_walk(ix, col, q, qn, qq, keep, ud, mode, top, st);
    Arena *a = top->a;
    float *rel = arena_alloc_raw(a, sizeof(float) * (ix->dims + 1)); /* the query from ix->from */
    memcpy(rel, qn, sizeof(float) * ix->dims);
    ivf_minus(rel, ix->from, ix->dims);
    const double rr = ivf_dotf(rel, rel, ix->dims);
    IvfEstQuery e;
    ivf_est_begin(&e, ix->est, rel, rr, top->k, mode, a, ix, qn, qq);
    BitQuery bq;
    if (ix->stride) bits_query(&bq, rel, ix->dims, a);
    double errs2;
    const double errs = ivf_est_errors(&e, &errs2);
    const ColTests *tests = ix->stride ? mode->tests : NULL;
    const bool ask = keep && !(tests && tests->all);
    const RowSlots *slots = tests && ix->slots.dead.len ? &ix->slots : NULL;
    uint32_t *tmp = arena_alloc_raw(a, sizeof(uint32_t) * PART * 2);
    Cands c = {arena_alloc_raw(a, sizeof(uint32_t) * PART), arena_alloc_raw(a, sizeof(float) * PART),
               arena_alloc_raw(a, sizeof(float) * PART), 0};
    Walk w = {ix, col, q, keep, ud, top, {0}, {0}, 0};
    const bool few = few_pass(mode, tests), tables = ivf_by_tables(ix) && !few;
    size_t ask_at = 8; /* lists */
    if (tests && mode->share < 0.02 && scan_better(ix, &e, mode, true, INFINITY)) return false; /* so few rows that the k nearest may be all over the lists */
    const double qf = ivf_dotf(qn, ix->from, ix->dims);
    double least = INFINITY;
    size_t look = 1; /* lists to read before the next look at whether that is enough */
    for (;;) {
        if (top->hn == top->k && st->lists_scanned >= look) {
            double D = ix->l2 ? top->h[0] * top->h[0] : 2 * top->h[0];
            if (D < least) ivf_est_beyond(&e, ix, qf, (least = D), a);
            if (ivf_est_enough(&e, D)) return true;
            if (st->lists_scanned >= ask_at) {
                ask_at = mode->share < FEW_SHARE ? st->lists_scanned * 2 : SIZE_MAX; /* (they may be far from the query) */
                if (scan_better(ix, &e, mode, tests != NULL, D)) return false;
            }
            look = st->lists_scanned + 1 + st->lists_scanned / 8;
        }
        if (far_fewer(ix, mode, tests != NULL, st->rows_tested, top->k, top->hn)) return false;
        int at = ivf_est_next(&e);
        if (at < 0) return true;
        const IvfList *L = &ix->lists[at];
        st->lists_scanned++;
        st->rows_tested += L->n;
        if (!ix->stride) {
            for (uint32_t m = 0; m < L->n; m++) {
                if (!want(&w, L->ent[m], ask)) return false;
            }
            if (!flush(&w)) return false;
            continue;
        }
        const double p = ivf_dotf(rel, ix->rel + (size_t)at * ix->dims, ix->dims), cc = ix->rnorm[at];
        const double d2 = rr + cc - 2 * p > 0 ? rr + cc - 2 * p : 0;
        const float more = rounding(L, rr, cc, qq);
        const uint8_t *cols = tables && L->n ? columns(ix, &ix->lists[at]) : NULL;
        if (cols && !bq.tab) bits_tables(&bq, a);
        ListView v = {.base = (float)(rr / 2 - p), .slack = (float)(errs * sqrt(d2 + (cols ? bq.tround : bq.round))),
                      .slack2 = (float)(errs2 * sqrt(d2 + bq.round2)), .slots = slots};
        for (uint32_t from = 0; from < L->n; from += PART) {
            v.n = L->n - from < PART ? L->n - from : PART;
            v.codes = L->bits + (size_t)from * ix->stride, v.codes2 = L->bits2 + (size_t)from * ix->stride2;
            v.cols = cols ? cols + from / BITS_BLOCK * bits_cols_block(ix->dims) : NULL;
            v.ent = L->ent + from;
            float lim = limit(&w) + more;
            bool fine;
            candidates(ix, &bq, &v, tests, few, lim, tmp, &c, &fine);
            /* until there are k rows: the ones that look nearest, so that
             * the limit is tight for all others */
            for (uint32_t tried = 0; top->hn < top->k && tried < c.n; tried++) {
                int i = ivf_argmin(c.est, (int)c.n);
                c.est[i] = c.low[i] = INFINITY;
                if (!want(&w, v.ent[c.pick[i] & ~CC_UNDECIDED], ask || (c.pick[i] & CC_UNDECIDED))) return false;
                if (top->hn + (size_t)w.nwait >= top->k && !flush(&w)) return false;
            }
            if (top->hn < top->k && !flush(&w)) return false;
            if (top->hn < top->k) continue; /* (that was all of them) */
            lim = limit(&w) + more;
            for (uint32_t i = 0; i < c.n; i++) {
                if (c.low[i] > lim) continue;
                const uint32_t m = c.pick[i] & ~CC_UNDECIDED;
                if (!fine) {
                    if (i + AHEAD < c.n) {
                        const uint8_t *next = v.codes2 + (size_t)(c.pick[i + AHEAD] & ~CC_UNDECIDED) * ix->stride2;
                        __builtin_prefetch(next);
                        __builtin_prefetch(next + 64);
                        if (v.cols) __builtin_prefetch(v.codes + (size_t)(c.pick[i + AHEAD] & ~CC_UNDECIDED) * ix->stride); /* (not read yet) */
                    }
                    float low;
                    refine(ix, &bq, &v, m, &low);
                    if (low > lim) continue;
                }
                if (!want(&w, v.ent[m], ask || (c.pick[i] & CC_UNDECIDED))) return false;
                lim = limit(&w) + more;
            }
            if (!flush(&w)) return false;
        }
    }
}

/* ---- method ivf_rank ---- */

/* A row in the race: its estimate and lower bound (half its squared
 * distance, by the short codes) and entry. */
typedef struct Ranked {
    float est, low;
    uint32_t ent; /* with CC_UNDECIDED: keep has to be asked */
} Ranked;

static void float_down(float *h, uint32_t n, uint32_t i) { /* max-heap */
    for (;;) {
        uint32_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < n && h[l] > h[m]) m = l;
        if (r < n && h[r] > h[m]) m = r;
        if (m == i) return;
        float t = h[i];
        h[i] = h[m], h[m] = t, i = m;
    }
}

/* The k smallest of the rows' estimates or upper bounds so far: h[0] once
 * there are k. */
static void kth_add(float *h, uint32_t *n, uint32_t k, float x) {
    if (*n < k) {
        uint32_t i = (*n)++;
        h[i] = x;
        while (i > 0 && h[(i - 1) / 2] < h[i]) {
            float t = h[i];
            h[i] = h[(i - 1) / 2], h[(i - 1) / 2] = t, i = (i - 1) / 2;
        }
    } else if (x < h[0]) {
        h[0] = x;
        float_down(h, *n, 0);
    }
}

static int by_est(const void *a, const void *b) {
    float x = ((const Ranked *)a)->est, y = ((const Ranked *)b)->est;
    return (x > y) - (x < y);
}

/* The r smallest estimates of v[0 .. n) to its front (quickselect). */
static void best_first(Ranked *v, uint32_t n, uint32_t r) {
    uint32_t lo = 0, hi = n;
    while (hi - lo > 1 && r > lo && r < hi) {
        float pivot = v[lo + (hi - lo) / 2].est;
        uint32_t i = lo, j = hi - 1;
        while (i <= j) {
            while (v[i].est < pivot) i++;
            while (v[j].est > pivot) j--;
            if (i <= j) {
                Ranked t = v[i];
                v[i] = v[j], v[j] = t;
                i++;
                if (j == 0) break;
                j--;
            }
        }
        if (r <= j) hi = j + 1;
        else if (r >= i) lo = i;
        else return;
    }
}

/* Below recall 1: the lists in the order and as far as ivf_est reads them,
 * the k-th distance taken from the codes (estimates when calibrated,
 * else upper bounds) instead of exact distances. The rows whose lower bounds stay within it are ranked by
 * their estimates from both codes: the best mode->rank get an exact
 * distance first, then the others whose lower bound is within the exact
 * k-th distance that gave. The bounds are the codes' error bounds times
 * mode->slack (below 1: calibrated per target, ivf_rank.c), so with
 * slack 1 the answer is the exact one among the rows of the lists read. */
static bool rank_walk(const Ivf *ix, int col, const float *q, const float *qn, double qq, IvfKeep keep, void *ud,
                      const IvfMode *mode, IvfTop *top, IvfStats *st) {
    enum { PART = 2048, AHEAD = 8 };
    Arena *a = top->a;
    float *rel = arena_alloc_raw(a, sizeof(float) * (ix->dims + 1));
    memcpy(rel, qn, sizeof(float) * ix->dims);
    ivf_minus(rel, ix->from, ix->dims);
    const double rr = ivf_dotf(rel, rel, ix->dims);
    IvfEstQuery e;
    ivf_est_begin(&e, ix->est, rel, rr, top->k, mode, a, ix, qn, qq);
    BitQuery bq;
    bits_query(&bq, rel, ix->dims, a);
    double errs2;
    const double slack = mode->slack > 0 ? mode->slack : 1;
    /* calibrated: the k-th distance from the estimates (the recall measured
     * includes what that leaves out); else from the upper bounds, so that
     * the rows of the lists read are searched exactly */
    const bool trust = slack < 1;
    const double errs = ivf_est_errors(&e, &errs2) * slack;
    errs2 *= slack;
    const ColTests *tests = mode->tests;
    const RowSlots *slots = tests && ix->slots.dead.len ? &ix->slots : NULL;
    uint32_t *tmp = arena_alloc_raw(a, sizeof(uint32_t) * PART * 2);
    Cands c = {arena_alloc_raw(a, sizeof(uint32_t) * PART), arena_alloc_raw(a, sizeof(float) * PART),
               arena_alloc_raw(a, sizeof(float) * PART), 0};
    const uint32_t k = (uint32_t)top->k;
    float *kth = arena_alloc_raw(a, sizeof(float) * (k + 1));
    uint32_t nkth = 0, nall = 0, cap = 1024;
    Ranked *all = arena_alloc_raw(a, sizeof(Ranked) * cap);
    float more = 0; /* (the largest of the lists'; a few ulps) */
    const bool few = few_pass(mode, tests), tables = ivf_by_tables(ix) && !few;
    size_t ask_at = 8;
    if (tests && mode->share < 0.02 && scan_better(ix, &e, mode, true, INFINITY)) return false;
    const double qf = ivf_dotf(qn, ix->from, ix->dims);
    double least = INFINITY;
    size_t look = 1;
    for (;;) {
        if (nkth == k && st->lists_scanned >= look) {
            double D = 2.0 * kth[0];
            if (D < least) ivf_est_beyond(&e, ix, qf, (least = D), a);
            if (ivf_est_enough(&e, D)) break;
            if (st->lists_scanned >= ask_at) {
                ask_at = mode->share < FEW_SHARE ? st->lists_scanned * 2 : SIZE_MAX; /* (they may be far from the query) */
                if (scan_better(ix, &e, mode, tests != NULL, D)) return false;
            }
            look = st->lists_scanned + 1 + st->lists_scanned / 8;
        }
        if (far_fewer(ix, mode, tests != NULL, st->rows_tested, k, nkth)) return false;
        int at = ivf_est_next(&e);
        if (at < 0) break;
        const IvfList *L = &ix->lists[at];
        st->lists_scanned++;
        st->rows_tested += L->n;
        const double p = ivf_dotf(rel, ix->rel + (size_t)at * ix->dims, ix->dims), cc = ix->rnorm[at];
        const double d2 = rr + cc - 2 * p > 0 ? rr + cc - 2 * p : 0;
        const float lmore = rounding(L, rr, cc, qq);
        if (lmore > more) more = lmore;
        const uint8_t *cols = tables && L->n ? columns(ix, &ix->lists[at]) : NULL;
        if (cols && !bq.tab) bits_tables(&bq, a);
        ListView v = {.base = (float)(rr / 2 - p), .slack = (float)(errs * sqrt(d2 + (cols ? bq.tround : bq.round))),
                      .slack2 = (float)(errs2 * sqrt(d2 + bq.round2)), .slots = slots};
        for (uint32_t from = 0; from < L->n; from += PART) {
            v.n = L->n - from < PART ? L->n - from : PART;
            v.codes = L->bits + (size_t)from * ix->stride, v.codes2 = L->bits2 + (size_t)from * ix->stride2;
            v.cols = cols ? cols + from / BITS_BLOCK * bits_cols_block(ix->dims) : NULL;
            v.ent = L->ent + from;
            float lim = (nkth == k ? kth[0] : INFINITY) + lmore;
            bool fine;
            candidates(ix, &bq, &v, tests, few, lim, tmp, &c, &fine);
            if (nall + c.n > cap) {
                uint32_t nc = cap;
                while (nall + c.n > nc) nc *= 2;
                all = arena_realloc(a, all, sizeof(Ranked) * cap, sizeof(Ranked) * nc);
                cap = nc;
            }
            for (uint32_t i = 0; i < c.n; i++) {
                if (c.low[i] > lim) continue;
                const uint32_t m = c.pick[i] & ~CC_UNDECIDED;
                float est = c.est[i], low = c.low[i];
                if (!fine) {
                    if (i + AHEAD < c.n) {
                        const uint8_t *next = v.codes2 + (size_t)(c.pick[i + AHEAD] & ~CC_UNDECIDED) * ix->stride2;
                        __builtin_prefetch(next);
                        __builtin_prefetch(next + 64);
                        if (v.cols) __builtin_prefetch(v.codes + (size_t)(c.pick[i + AHEAD] & ~CC_UNDECIDED) * ix->stride); /* (not read yet) */
                    }
                    est = refine(ix, &bq, &v, m, &low);
                    if (low > lim) continue;
                }
                kth_add(kth, &nkth, k, trust ? est : 2 * est - low);
                all[nall++] = (Ranked){est, low, v.ent[m] | (c.pick[i] & CC_UNDECIDED)};
                if (nkth == k) lim = kth[0] + lmore;
            }
        }
    }
    /* exact distances for the best, nearest first (their rows read together) */
    const uint32_t R = (uint32_t)mode->rank < nall ? (uint32_t)mode->rank : nall;
    best_first(all, nall, R);
    qsort(all, R, sizeof *all, by_est);
    Walk w = {ix, col, q, keep, ud, top, {0}, {0}, 0};
    for (uint32_t i = 0; i < R; i++) {
        if (!want(&w, all[i].ent & ~CC_UNDECIDED, (all[i].ent & CC_UNDECIDED) != 0)) return false;
    }
    if (!flush(&w)) return false;
    /* the others that may still be nearer than the k-th */
    for (uint32_t i = R; i < nall; i++) {
        if (all[i].low > limit(&w) + more) continue;
        if (!want(&w, all[i].ent & ~CC_UNDECIDED, (all[i].ent & CC_UNDECIDED) != 0)) return false;
    }
    if (!flush(&w)) return false;
    if (top->hn >= top->k) return true;
    /* fewer than k: keep turned down rows, or the lists read hold fewer:
     * search as ivf_est does */
    top->hn = top->nc = 0;
    IvfMode plain = *mode;
    plain.rank = 0;
    return ivf_est_walk(ix, col, q, qn, qq, keep, ud, &plain, top, st);
}
