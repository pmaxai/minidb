/* The search of method ivf_est below recall 1: lists in the order of what
 * may be in them, until few of the nearest rows can be missing
 * (ivf_est.c); in each, the rows whose short codes (ivf_bits.h) do not say
 * they are farther than the k-th so far get their exact distance. */
#include "ivf_int.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "bert_pool.h"
#include "colcache.h"

enum { BATCH = 4 }; /* rows read together: their misses overlap */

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
    const uint32_t *ent;
    const uint32_t *posof; /* the positions of entries (NULL: the same) */
    uint32_t n;
} ListView;

/* Candidates: member numbers (with CC_UNDECIDED: keep has to be asked),
 * estimates of half their squared distances and the least these may be. */
typedef struct Cands {
    uint32_t *pick;
    float *est, *low;
    uint32_t n;
} Cands;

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
        c->n = bits_scan(bq, v->codes, v->n, v->base, v->slack, lim, c->pick, c->est, c->low);
        if (!tests) return;
        /* the filter's terms for those left */
        for (uint32_t i = 0; i < c->n; i++) tmp[i] = v->ent[c->pick[i]];
        for (uint32_t i = 0; v->posof && i < c->n; i++) tmp[i] = v->posof[tmp[i]];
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
    if (v->posof) {
        for (uint32_t i = 0; i < v->n; i++) tmp[i] = v->posof[v->ent[i]];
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

/* Whether reading all rows the filter keeps, on all cores, is quicker than
 * this search is likely to be; the k-th nearest is within D (squared). In
 * nanoseconds per row: tested and, if it passes, looked at. */
static bool scan_better(const Ivf *ix, const IvfEstQuery *e, const IvfMode *mode, bool tests, double D) {
    double rows = (double)ivf_est_rows(e, D), all = (double)ix->slots.live;
    return tests ? rows * (8 + mode->share * 100) > all * (0.1 + mode->share * 60) : rows > all / 4;
}

static bool rank_walk(const Ivf *ix, int col, const float *q, const float *qn, double qq, IvfKeep keep, void *ud,
                      const IvfMode *mode, IvfTop *top, IvfStats *st);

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
    ivf_est_begin(&e, ix->est, rel, rr, top->k, mode, a);
    BitQuery bq;
    if (ix->stride) bits_query(&bq, rel, ix->dims, a);
    double errs2;
    const double errs = ivf_est_errors(&e, &errs2);
    const ColTests *tests = ix->stride ? mode->tests : NULL;
    const bool ask = keep && !(tests && tests->all);
    const uint32_t *posof = tests ? ivf_positions((Ivf *)ix) : NULL;
    uint32_t *tmp = arena_alloc_raw(a, sizeof(uint32_t) * PART * 2);
    Cands c = {arena_alloc_raw(a, sizeof(uint32_t) * PART), arena_alloc_raw(a, sizeof(float) * PART),
               arena_alloc_raw(a, sizeof(float) * PART), 0};
    Walk w = {ix, col, q, keep, ud, top, {0}, {0}, 0};
    bool asked = false;
    if (tests && mode->share < 0.02) { /* so few rows that the k nearest may be all over the lists */
        asked = true;
        if (scan_better(ix, &e, mode, true, INFINITY)) return false;
    }
    size_t look = 1; /* lists to read before the next look at whether that is enough */
    for (;;) {
        if (top->hn == top->k && st->lists_scanned >= look) {
            double D = ix->l2 ? top->h[0] * top->h[0] : 2 * top->h[0];
            if (ivf_est_enough(&e, D)) return true;
            if (!asked && st->lists_scanned >= 8) {
                asked = true;
                if (scan_better(ix, &e, mode, tests != NULL, D)) return false;
            }
            look = st->lists_scanned + 1 + st->lists_scanned / 8;
        }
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
        const float more = (float)(ivf_d2_error(rr, cc) + 1e-7 * (qq + 1)); /* the rounding of the numbers themselves */
        ListView v = {.base = (float)(rr / 2 - p), .slack = (float)(errs * sqrt(d2 + bq.round)),
                      .slack2 = (float)(errs2 * sqrt(d2 + bq.round2)), .posof = posof};
        for (uint32_t from = 0; from < L->n; from += PART) {
            v.n = L->n - from < PART ? L->n - from : PART;
            v.codes = L->bits + (size_t)from * ix->stride, v.codes2 = L->bits2 + (size_t)from * ix->stride2;
            v.ent = L->ent + from;
            float lim = limit(&w) + more;
            bool fine;
            candidates(ix, &bq, &v, tests, mode->share < 0.25, lim, tmp, &c, &fine);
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

/* A thread's part of a rank walk: the k smallest estimates (or upper
 * bounds) of its rows, its rows in the race, and per list buffers. all
 * grows in the arena, or with xrealloc when there is none (helpers). */
typedef struct Lane {
    float *kth;
    uint32_t nkth, nall, cap;
    Ranked *all;
    Cands c;
    uint32_t *tmp;
    float more; /* (the largest of the lists'; a few ulps) */
} Lane;

/* What every list of a rank walk needs: the query and the bounds' scale. */
typedef struct RankQuery {
    const Ivf *ix;
    const IvfMode *mode;
    const ColTests *tests;
    const uint32_t *posof;
    const float *rel;
    BitQuery bq;
    double rr, qq, errs, errs2;
    bool trust;
    uint32_t k;
} RankQuery;

enum { RPART = 2048, RAHEAD = 8 };

static void lane_init(Lane *ln, uint32_t k, Arena *a) {
    ln->kth = arena_alloc_raw(a, sizeof(float) * (k + 1));
    ln->nkth = ln->nall = 0;
    ln->cap = 1024;
    ln->all = NULL;
    ln->tmp = arena_alloc_raw(a, sizeof(uint32_t) * RPART * 2);
    ln->c = (Cands){arena_alloc_raw(a, sizeof(uint32_t) * RPART), arena_alloc_raw(a, sizeof(float) * RPART),
                    arena_alloc_raw(a, sizeof(float) * RPART), 0};
    ln->more = 0;
}

/* Least of floats shared between threads. */
static void share_min(_Atomic float *x, float v) {
    float cur = atomic_load_explicit(x, memory_order_relaxed);
    while (v < cur && !atomic_compare_exchange_weak_explicit(x, &cur, v, memory_order_relaxed, memory_order_relaxed)) {
    }
}

/* The rows of list at whose lower bounds stay within the k-th so far (or
 * within *share, the least k-th of the threads walking together, when that
 * is less: kept up to date both ways) into ln. */
static void rank_list(const RankQuery *rq, Lane *ln, int at, _Atomic float *share, Arena *a) {
    const Ivf *ix = rq->ix;
    const uint32_t k = rq->k;
    const IvfList *L = &ix->lists[at];
    const double p = ivf_dotf(rq->rel, ix->rel + (size_t)at * ix->dims, ix->dims), cc = ix->rnorm[at];
    const double d2 = rq->rr + cc - 2 * p > 0 ? rq->rr + cc - 2 * p : 0;
    const float lmore = (float)(ivf_d2_error(rq->rr, cc) + 1e-7 * (rq->qq + 1));
    if (lmore > ln->more) ln->more = lmore;
    ListView v = {.base = (float)(rq->rr / 2 - p), .slack = (float)(rq->errs * sqrt(d2 + rq->bq.round)),
                  .slack2 = (float)(rq->errs2 * sqrt(d2 + rq->bq.round2)), .posof = rq->posof};
    for (uint32_t from = 0; from < L->n; from += RPART) {
        v.n = L->n - from < RPART ? L->n - from : RPART;
        v.codes = L->bits + (size_t)from * ix->stride, v.codes2 = L->bits2 + (size_t)from * ix->stride2;
        v.ent = L->ent + from;
        float kl = ln->nkth == k ? ln->kth[0] : INFINITY, cap = share ? atomic_load_explicit(share, memory_order_relaxed) : INFINITY;
        float lim = (kl < cap ? kl : cap) + lmore;
        bool fine;
        Cands *c = &ln->c;
        candidates(ix, &rq->bq, &v, rq->tests, rq->mode->share < 0.25, lim, ln->tmp, c, &fine);
        if (ln->nall + c->n > ln->cap || !ln->all) {
            uint32_t nc = ln->cap;
            while (ln->nall + c->n > nc) nc *= 2;
            if (!ln->all) ln->all = a ? arena_alloc_raw(a, sizeof(Ranked) * nc) : xmalloc(sizeof(Ranked) * nc);
            else if (a) ln->all = arena_realloc(a, ln->all, sizeof(Ranked) * ln->cap, sizeof(Ranked) * nc);
            else ln->all = xrealloc(ln->all, sizeof(Ranked) * nc);
            ln->cap = nc;
        }
        for (uint32_t i = 0; i < c->n; i++) {
            if (share && !(i & 7)) {
                cap = atomic_load_explicit(share, memory_order_relaxed);
                lim = (kl < cap ? kl : cap) + lmore;
            }
            if (c->low[i] > lim) continue;
            const uint32_t m = c->pick[i] & ~CC_UNDECIDED;
            float est = c->est[i], low = c->low[i];
            if (!fine) {
                if (i + RAHEAD < c->n) {
                    const uint8_t *next = v.codes2 + (size_t)(c->pick[i + RAHEAD] & ~CC_UNDECIDED) * ix->stride2;
                    __builtin_prefetch(next);
                    __builtin_prefetch(next + 64);
                }
                est = refine(ix, &rq->bq, &v, m, &low);
                if (low > lim) continue;
            }
            kth_add(ln->kth, &ln->nkth, k, rq->trust ? est : 2 * est - low);
            ln->all[ln->nall++] = (Ranked){est, low, v.ent[m] | (c->pick[i] & CC_UNDECIDED)};
            if (ln->nkth == k) {
                kl = ln->kth[0];
                if (share) share_min(share, kl);
                lim = (kl < cap ? kl : cap) + lmore;
            }
        }
    }
}

static bool rank_finish(const Ivf *ix, int col, const float *q, const float *qn, double qq, IvfKeep keep, void *ud,
                        const IvfMode *mode, IvfTop *top, IvfStats *st, Ranked *all, uint32_t nall, float more);
/* The lists of a rank walk on two cores (exploration, MINIDB_PAR): the
 * caller and a helper (bert_pool.h) each take the next list in ivf_est's
 * order; each keeps its own rows and k smallest, and lists are cut with
 * the least of the two k-ths (at least the k-th of all: so no row the
 * walk alone would keep is lost). Stopping is decided as alone, on that
 * k-th, under a lock with the order. */
static inline void relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

typedef struct ParWalk {
    const RankQuery *rq;
    IvfEstQuery *e;
    atomic_flag lock;
    bool done, give_up, asked;
    size_t lists, rows, look;
    _Atomic float kbest;
    Lane lane[2];
    Parts parts;
} ParWalk;

static void par_lists(void *arg) {
    ParWalk *pw = arg;
    int tried = 0, me = part_take(&pw->parts, &tried);
    if (me < 0) return;
    Lane *ln = &pw->lane[me];
    const RankQuery *rq = pw->rq;
    for (;;) {
        while (atomic_flag_test_and_set_explicit(&pw->lock, memory_order_acquire)) relax();
        int at = -1;
        if (!pw->done) {
            const float kb = atomic_load(&pw->kbest);
            if (kb < INFINITY && pw->lists >= pw->look) {
                const double D = 2.0 * kb;
                if (ivf_est_enough(pw->e, D)) pw->done = true;
                else if (!pw->asked && pw->lists >= 8) {
                    pw->asked = true;
                    if (scan_better(rq->ix, pw->e, rq->mode, false, D)) pw->done = pw->give_up = true;
                }
                pw->look = pw->lists + 1 + pw->lists / 8;
            }
            if (!pw->done && (at = ivf_est_next(pw->e)) < 0) pw->done = true;
            if (at >= 0) pw->lists++, pw->rows += rq->ix->lists[at].n;
        }
        atomic_flag_clear_explicit(&pw->lock, memory_order_release);
        if (at < 0) return;
        rank_list(rq, ln, at, &pw->kbest, NULL);
    }
}

/* -1: not on two cores (do it alone); 0: a scan is better; 1: the rows in
 * the race in *all (arena). */
static int rank_walk_par(const RankQuery *rq, IvfEstQuery *e, IvfStats *st, Arena *a, Ranked **all, uint32_t *nall,
                         float *more) {
    static int mode = -1, calls;
    if (mode < 0) mode = getenv("MINIDB_PAR") ? atoi(getenv("MINIDB_PAR")) : 1;
    extern int ivf_dots_serial; /* (MINIDB_PAR=2: the A/B timing in ivf_est.c alternates it) */
    (void)calls;
    if (!mode || (mode == 2 && ivf_dots_serial) || pool_me || pool_nosplit || !pool_ready() || pool_threads() < 2) return -1;
    ParWalk pw = {.rq = rq, .e = e, .lock = ATOMIC_FLAG_INIT, .look = 1, .parts = {.n = 2}};
    atomic_init(&pw.kbest, INFINITY);
    lane_init(&pw.lane[0], rq->k, a);
    lane_init(&pw.lane[1], rq->k, a);
    if (!pool_try_run(par_lists, &pw)) return -1;
    st->lists_scanned += pw.lists;
    st->rows_tested += pw.rows;
    if (pw.give_up) {
        free(pw.lane[0].all), free(pw.lane[1].all);
        return 0;
    }
    /* as one walk would have: only the rows whose lower bounds are within
     * the k-th of all (the others would only crowd the best R) */
    float kth = INFINITY, *h = arena_alloc_raw(a, sizeof(float) * (rq->k + 1));
    uint32_t nh = 0;
    for (int l = 0; l < 2; l++) {
        for (uint32_t i = 0; i < pw.lane[l].nall; i++) {
            const Ranked *r = &pw.lane[l].all[i];
            kth_add(h, &nh, rq->k, rq->trust ? r->est : 2 * r->est - r->low);
        }
    }
    if (nh == rq->k) kth = h[0];
    *more = pw.lane[0].more > pw.lane[1].more ? pw.lane[0].more : pw.lane[1].more;
    *all = arena_alloc_raw(a, sizeof(Ranked) * (pw.lane[0].nall + pw.lane[1].nall + 1));
    uint32_t n = 0;
    for (int l = 0; l < 2; l++) {
        for (uint32_t i = 0; i < pw.lane[l].nall; i++) {
            if (pw.lane[l].all[i].low <= kth + *more) (*all)[n++] = pw.lane[l].all[i];
        }
        free(pw.lane[l].all);
    }
    *nall = n;
    return 1;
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
    Arena *a = top->a;
    RankQuery rq = {.ix = ix, .mode = mode, .tests = mode->tests, .qq = qq, .k = (uint32_t)top->k};
    float *rel = arena_alloc_raw(a, sizeof(float) * (ix->dims + 1));
    memcpy(rel, qn, sizeof(float) * ix->dims);
    ivf_minus(rel, ix->from, ix->dims);
    rq.rel = rel;
    rq.rr = ivf_dotf(rel, rel, ix->dims);
    IvfEstQuery e;
    ivf_est_begin(&e, ix->est, rel, rq.rr, top->k, mode, a);
    bits_query(&rq.bq, rel, ix->dims, a);
    const double slack = mode->slack > 0 ? mode->slack : 1;
    /* calibrated: the k-th distance from the estimates (the recall measured
     * includes what that leaves out); else from the upper bounds, so that
     * the rows of the lists read are searched exactly */
    rq.trust = slack < 1;
    rq.errs = ivf_est_errors(&e, &rq.errs2) * slack;
    rq.errs2 *= slack;
    rq.posof = rq.tests ? ivf_positions((Ivf *)ix) : NULL;
    if (!rq.tests && !keep) {
        Ranked *all;
        uint32_t nall;
        float more;
        int r = rank_walk_par(&rq, &e, st, a, &all, &nall, &more);
        if (r == 0) return false;
        if (r > 0) return rank_finish(ix, col, q, qn, qq, keep, ud, mode, top, st, all, nall, more);
    }
    Lane ln;
    lane_init(&ln, rq.k, a);
    const uint32_t k = rq.k;
    bool asked = false;
    if (rq.tests && mode->share < 0.02) {
        asked = true;
        if (scan_better(ix, &e, mode, true, INFINITY)) return false;
    }
    size_t look = 1;
    for (;;) {
        if (ln.nkth == k && st->lists_scanned >= look) {
            double D = 2.0 * ln.kth[0];
            if (ivf_est_enough(&e, D)) break;
            if (!asked && st->lists_scanned >= 8) {
                asked = true;
                if (scan_better(ix, &e, mode, rq.tests != NULL, D)) return false;
            }
            look = st->lists_scanned + 1 + st->lists_scanned / 8;
        }
        int at = ivf_est_next(&e);
        if (at < 0) break;
        st->lists_scanned++;
        st->rows_tested += ix->lists[at].n;
        rank_list(&rq, &ln, at, NULL, a);
    }
    return rank_finish(ix, col, q, qn, qq, keep, ud, mode, top, st, ln.all, ln.nall, ln.more);
}

static bool rank_finish(const Ivf *ix, int col, const float *q, const float *qn, double qq, IvfKeep keep, void *ud,
                        const IvfMode *mode, IvfTop *top, IvfStats *st, Ranked *all, uint32_t nall, float more) {
    /* exact distances for the best, nearest first (their rows read together) */
    const uint32_t R = (uint32_t)mode->rank < nall ? (uint32_t)mode->rank : nall;
    if (R) {
        best_first(all, nall, R);
        qsort(all, R, sizeof *all, by_est);
    }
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
