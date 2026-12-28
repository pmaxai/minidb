/* Aggregates read from column copies: see agg_scan_copies in exec_int.h. */
#include <string.h>

#include "aggstep.h"
#include "colcache.h"
#include "colexpr.h"
#include "computed.h"
#include "groupkeys.h"
#include "colindex.h"
#include "exec_int.h"

/* count, sum, total, avg, min or max of one value. */
static bool plain_call(const Expr *call, AggKind kind) {
    return (kind == AGG_COUNT || kind == AGG_SUM || kind == AGG_TOTAL || kind == AGG_AVG || kind == AGG_MIN || kind == AGG_MAX) &&
           !call->distinct && !call->nagg_order && call->nargs == 1;
}

/* The argument column of call when the fast loop can take it from a copy
 * (-1: count(*)); -2 when the call needs the general path. */
static int arg_col(const Expr *call, AggKind kind, const Table *t) {
    if (kind == AGG_COUNT_STAR) return -1;
    if (!plain_call(call, kind) && !counts_distinct(call, kind)) return -2;
    const Expr *a = call->args[0];
    if (a->kind != EX_COLUMN || a->depth != 0 || a->col < 0 || a->col >= t->ncols) return -2;
    if (t->cols[a->col].coll) return -2; /* (text min/max by prefixes are BINARY) */
    return a->col;
}

/* One row's step of every aggregate (count(*): cols[i] = -1). */
static inline __attribute__((always_inline)) bool step_row(AggState *states, const AggKind *kinds, Expr *const *calls, const int *cols,
                            const ColView *view, int nagg, const Table *t, size_t p, EvalCtx *ctx) {
    for (int i = 0; i < nagg; i++) {
        if (cols[i] < 0) states[i].count++;
        else if (!step_one(&states[i], kinds[i], calls[i], &view[i], t, cols[i], p, ctx, NULL)) return false;
    }
    return true;
}

/* Listed rows are spread over the copies: their entries some rows ahead. */
static inline __attribute__((always_inline)) void prefetch_copies(const ColView *view, const int *cols, int nagg, size_t p) {
    for (int i = 0; i < nagg; i++) {
        if (cols[i] < 0) continue;
        __builtin_prefetch(&view[i].kind[p]);
        __builtin_prefetch(&view[i].iv[p]);
    }
}

static bool keys_told(const Table *t, const int *kcols, int nk) {
    for (int k = 0; k < nk; k++) {
        if (!computed_keys_told(t, kcols[k])) return false;
    }
    return true;
}

/* Arguments and keys that are computed: numbers (made, kmade), or columns of
 * values that have copies (their numbers go to cols and kcols). */
typedef struct Made {
    Expr *const *keys, *const *calls;
    const AggKind *kinds;
    int nagg, nk, *cols, *kcols;
    const ColExpr *made[AGG_COPIES_MAX], *kmade[AGG_KEYS_MAX];
    bool any; /* … some of them */
} Made;

/* Those left get ready, if it is worth it for `rows` rows (0: those that are
 * there); false: not all are. */
static bool make_ready(EvalCtx *ctx, Table *t, Made *mk, size_t rows) {
    for (int i = 0; i < mk->nagg; i++) {
        if (mk->cols[i] != -2) continue;
        const Expr *e = mk->calls[i]->args[0];
        const bool each = counts_distinct(mk->calls[i], mk->kinds[i]);
        const ColExpr *x = colexpr_of(ctx, e, t, rows);
        if (each && (!x || x->text != -1)) { /* (short texts will do, too) */
            const int c = computed_key(ctx, e, t, rows);
            if (c < 0) return false;
            mk->cols[i] = c;
            continue;
        }
        if (!x || x->text == -2) return false;
        mk->made[i] = x;
        mk->cols[i] = x->text < 0 ? 0 : x->text;
        mk->any = true;
    }
    for (int k = 0; k < mk->nk; k++) {
        if (mk->kcols[k] >= 0 || mk->kmade[k]) continue;
        const ColExpr *x = colexpr_of(ctx, mk->keys[k], t, rows);
        if (x && x->text == -1 && colexpr_column(x) >= 0) {
            mk->kcols[k] = colexpr_column(x);
        } else if (x && x->text == -1) {
            mk->kmade[k] = x;
            mk->any = true;
        } else if ((mk->kcols[k] = computed_key(ctx, mk->keys[k], t, rows)) < 0) {
            return false;
        }
    }
    return true;
}

/* (Distances are worked out where they are asked for.) */
static bool possible(EvalCtx *ctx, const Expr *e, Table *t) {
    const ColExpr *x = NULL;
    return computed_possible(ctx, e, t) || ((x = colexpr_of(ctx, e, t, t->rows.len)) != NULL && x->ndist);
}

static bool may_be_ready(EvalCtx *ctx, Table *t, const Made *mk) {
    for (int i = 0; i < mk->nagg; i++) {
        if (mk->cols[i] == -2 && !possible(ctx, mk->calls[i]->args[0], t)) return false;
    }
    for (int k = 0; k < mk->nk; k++) {
        if (mk->kcols[k] < 0 && !mk->kmade[k] && !possible(ctx, mk->keys[k], t)) return false;
    }
    return true;
}

/* The checks both copy paths share: one table scanned in scan_next's
 * order without a WHERE left to test (or one the copies decide: *ixp
 * lists its rows), simple aggregates (cols: their
 * argument columns) whose copies are cheap to read (view), the copies of
 * the nk key columns kcols too (into kviews), and the rows
 * as lo … hi (positions, or indexes into *ixp). */
bool agg_copy_setup(Scan *sc, const Expr *where, Expr *const *calls, const AggKind *kinds, int nagg, int *cols,
                    ColView *view, Expr *const *keys, int *kcols, int nk, ColView *kviews, const uint32_t **ixp, size_t *lo,
                    size_t *hi, OrdView *ord, bool *ordered) {
    const SourceList *sl = sc->sl;
    if (sl->n != 1 || nagg > AGG_COPIES_MAX || !colcache_on()) return false;
    if (sc->reverse || sc->started || sc->done) return false;
    Table *t = sl->src[0].t;
    const Db *db = sc->ctx->db;
    if (t->fts || t->stream || (db && (db->plan || db->dry))) return false;
    Made mk = {.keys = keys, .calls = calls, .kinds = kinds, .nagg = nagg, .nk = nk, .cols = cols, .kcols = kcols};
    const ColExpr **made = mk.made, **kmade = mk.kmade;
    for (int i = 0; i < nagg; i++) {
        cols[i] = arg_col(calls[i], kinds[i], t);
        if (cols[i] == -2 && !counts_distinct(calls[i], kinds[i]) && !plain_call(calls[i], kinds[i])) return false;
    }
    const bool tested = !where || sc->exact, ready = make_ready(sc->ctx, t, &mk, 0);
    if (!ready && (t->rows.len < AGG_COPIES_MIN_ROWS * 8 || (!tested && !may_be_ready(sc->ctx, t, &mk)))) return false;
    /* the rows scan_next would yield, in its order */
    *ixp = sc->ix;
    *lo = 0, *hi = t->rows.len;
    if (!tested) {
        /* a WHERE of terms on the copies only (cc scan): the positions
         * that pass */
        uint32_t *pos;
        size_t m;
        if (!scan_cc_list(sc, t, (Expr *)where, &pos, &m)) return false;
        *ixp = pos;
        *hi = m;
    } else if (sc->ix) {
        *hi = sc->ix_n;
    } else if (sc->narrowed) {
        *lo = sc->next, *hi = sc->end < t->rows.len ? sc->end : t->rows.len;
    }
    if (!ready && (*hi <= *lo || !make_ready(sc->ctx, t, &mk, *hi - *lo))) return false;
    const bool any_made = mk.any;
    if (*hi < *lo + AGG_COPIES_MIN_ROWS) return false;
    if (any_made) { /* (for every row of the table) */
        bool far = true; /* (distances cost the most: those of the rows listed do) */
        for (int i = 0; i < nagg; i++) far = far && (!made[i] || made[i]->ndist);
        for (int k = 0; k < nk; k++) far = far && (!kmade[k] || kmade[k]->ndist);
        const uint32_t *some = *ixp ? *ixp + *lo : NULL;
        const size_t n = *hi - *lo;
        if (n * (!some ? 2 : far ? 32 : 8) < t->rows.len) return false;
        for (int i = 0; i < nagg; i++) {
            if (made[i] && !colexpr_view(sc->ctx, made[i], t, some, n, &view[i])) return false;
        }
        for (int k = 0; k < nk; k++) {
            if (kmade[k] && !colexpr_view(sc->ctx, kmade[k], t, some, n, &kviews[k])) return false;
        }
    }
    /* the whole table: every row would be read anyway, so the copies are
     * brought up to date at once, in one pass */
    if (!*ixp && *lo == 0 && *hi == t->rows.len) {
        int want[AGG_COPIES_MAX + AGG_KEYS_MAX], slot[AGG_COPIES_MAX + AGG_KEYS_MAX], nw = 0;
        ColView got[AGG_COPIES_MAX + AGG_KEYS_MAX];
        for (int i = 0; i < nagg; i++) {
            if (cols[i] >= 0 && !made[i]) slot[nw] = i, want[nw++] = cols[i];
        }
        for (int k = 0; k < nk; k++) {
            if (!kmade[k]) slot[nw] = -1 - k, want[nw++] = kcols[k];
        }
        if (!colcache_views(t, want, nw, got)) return false;
        for (int k = 0; k < nw; k++) {
            if (slot[k] >= 0) view[slot[k]] = got[k];
            else kviews[-1 - slot[k]] = got[k];
        }
        return keys_told(t, kcols, nk) && keys_told(t, cols, nagg);
    }
    bool all = true;
    if (ord && !any_made && *ixp && *ixp == sc->ix) { /* a slice of a column index: in that index's order, if it is worth that now */
        int r = 1;
        for (int i = 0; i < nagg && r >= 0; i++) {
            if (cols[i] < 0) continue;
            const bool sums = kinds[i] != AGG_MIN && kinds[i] != AGG_MAX;
            const int one = colcache_ordered(t, cols[i], *ixp + *lo, *hi - *lo, sums, &ord[i]);
            r = one < 0 ? -1 : one == 0 ? 0 : r;
        }
        if (r > 0) return *ordered = true;
        for (int i = 0; i < nagg && r == 0 && all; i++) all = cols[i] < 0 || colcache_view_fresh(t, cols[i], &view[i]);
        if (r == 0) return all;
    }
    /* every copy asked for (a refusal counts as wanting it: the next such
     * query builds them all) */
    for (int i = 0; i < nagg; i++) {
        if (cols[i] >= 0 && !made[i] && !colcache_view_cheap(t, cols[i], *hi - *lo, &view[i])) all = false;
    }
    for (int k = 0; k < nk; k++) {
        if (!kmade[k] && !colcache_view_cheap(t, kcols[k], *hi - *lo, &kviews[k])) all = false;
    }
    return all && keys_told(t, kcols, nk) && keys_told(t, cols, nagg);
}

/* A block of integers without NULLs into a sum that they cannot make
 * overflow; false: nothing was added. */
static bool sum_ints(AggState *st, const uint8_t *k, const int64_t *v, size_t n) {
    const uint64_t edge = 1ull << 48;
    uint64_t far = 0, sum = 0;
    uint8_t other = 0;
    for (size_t i = 0; i < n; i++) other |= k[i] ^ 1;
    if (other || st->approx || st->isum > INT64_MAX / 2 || st->isum < INT64_MIN / 2) return false;
    for (size_t i = 0; i < n; i++) far |= (uint64_t)((uint64_t)v[i] + edge >= 2 * edge);
    if (far) return false;
    for (size_t i = 0; i < n; i++) sum += (uint64_t)v[i];
    st->isum += (int64_t)sum;
    st->count += (int64_t)n;
    return true;
}

/* One aggregate over the rows lo … hi - 1, or those listed there, without a
 * look at which row its value came from. */
static inline __attribute__((always_inline)) bool one_agg(AggState *st, AggKind kind, Expr *call, const ColView *w, int col, const Table *t,
                                                          const uint32_t *ix, size_t lo, size_t hi, EvalCtx *ctx) {
    enum { STEP = 2048 };
    TextBest tb = {0};
    for (size_t x = lo; x < hi;) {
        const size_t end = hi - x < STEP ? hi : x + STEP;
        if (!ix && kind == AGG_COUNT) {
            size_t some = 0;
            for (size_t i = x; i < end; i++) some += w->kind[i] != 0;
            st->count += (int64_t)some;
        } else if (ix || (kind != AGG_SUM && kind != AGG_TOTAL && kind != AGG_AVG) || !sum_ints(st, w->kind + x, w->iv + x, end - x)) {
            for (size_t i = x; i < end; i++) {
                if (ix && i + 16 < hi) {
                    __builtin_prefetch(&w->kind[ix[i + 16]]);
                    __builtin_prefetch(&w->iv[ix[i + 16]]);
                }
                if (!step_one(st, kind, call, w, t, col, ix ? ix[i] : i, ctx, &tb)) return false;
            }
        }
        x = end;
    }
    return true;
}

static bool one_agg_any(AggState *st, AggKind kind, Expr *call, const ColView *w, int col, const Table *t, const uint32_t *ix, size_t lo,
                        size_t hi, EvalCtx *ctx) {
#define ONE(K) (ix ? one_agg(st, K, call, w, col, t, ix, lo, hi, ctx) : one_agg(st, K, call, w, col, t, NULL, lo, hi, ctx))
    switch (kind) {
    case AGG_COUNT: return ONE(AGG_COUNT);
    case AGG_SUM: return ONE(AGG_SUM);
    case AGG_TOTAL: return ONE(AGG_TOTAL);
    case AGG_AVG: return ONE(AGG_AVG);
    case AGG_MIN: return ONE(AGG_MIN);
    default: return ONE(AGG_MAX);
    }
#undef ONE
}

/* The number of different values of column col (copy w) in the m rows;
 * -1: they are not told apart that way. */
static int64_t different(Table *t, const ColView *w, int col, const uint32_t *ix, size_t lo, size_t m) {
    const GroupKey k = group_key_of(t, w, col);
    GroupNumbers g;
    if (!group_numbers(t, &k, 1, ix, lo, m, &g)) return -1;
    int64_t n = (int64_t)g.n;
    for (size_t j = 0; j < g.n; j++) n -= w->kind[ix ? ix[lo + g.first[j]] : lo + g.first[j]] == 0;
    group_numbers_free(&g);
    return n;
}

static bool scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                        AggState *states, size_t *rowpos, bool *any, bool *ok, int64_t *distinct);

bool agg_scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                     AggState *states, size_t *rowpos, bool *any, bool *ok) {
    int64_t distinct[AGG_COPIES_MAX];
    if (nagg > AGG_COPIES_MAX || !scan_copies(sc, s, calls, kinds, nagg, bare_agg, states, rowpos, any, ok, distinct)) return false;
    for (int i = 0; i < nagg; i++) {
        if (counts_distinct(calls[i], kinds[i])) states[i].count = distinct[i];
    }
    return true;
}

static bool scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                        AggState *states, size_t *rowpos, bool *any, bool *ok, int64_t *distinct) {
    *ok = true;
    *any = false;
    int cols[AGG_COPIES_MAX];
    ColView view[AGG_COPIES_MAX];
    size_t lo = 0, hi = 0;
    const uint32_t *ix = NULL;
    OrdView ord[AGG_COPIES_MAX];
    bool ordered = false, some = false;
    for (int i = 0; i < nagg; i++) some = some || counts_distinct(calls[i], kinds[i]);
    if (s->ngroup || nagg < 1 || !agg_copy_setup(sc, s->where, calls, kinds, nagg, cols, view, NULL, NULL, 0, NULL, &ix, &lo, &hi, some ? NULL : ord, &ordered))
        return false;
    Table *t = sc->sl->src[0].t;
    if (some) {
        size_t end = lo;
        while (end < hi && (ix ? ix[end] : end) < t->rows.len) end++;
        for (int i = 0; i < nagg; i++) {
            if (!counts_distinct(calls[i], kinds[i])) continue;
            if ((distinct[i] = different(t, &view[i], cols[i], ix, lo, end - lo)) < 0) return false;
            cols[i] = -1; /* (nothing to read row by row) */
        }
    }
    EvalCtx *ctx = sc->ctx;
    size_t n = t->rows.len, rp = 0;
    bool first = true;
    if (ordered) { /* one aggregate after the other */
        const size_t m = hi - lo;
        rp = ix[lo];
        for (int i = 0; i < nagg; i++) {
            AggState *st = &states[i];
            const OrdView *o = &ord[i];
            if (cols[i] < 0) {
                st->count += (int64_t)m;
                continue;
            }
            if (o->sum && kinds[i] != AGG_MIN && kinds[i] != AGG_MAX) { /* (as int_step for each: no sum overflows) */
                if (kinds[i] != AGG_COUNT) st->isum += o->sum[m] - o->sum[0];
                st->count += (int64_t)m - (o->nulls ? o->nulls[m] - o->nulls[0] : 0);
                continue;
            }
            const ColView v = {o->kind, o->iv, m};
            for (size_t x = 0; x < m; x++) {
                if (!step_one_at(st, kinds[i], calls[i], &v, x, t, cols[i], ix[lo + x], ctx, NULL)) {
                    *ok = false;
                    sc->done = true;
                    return true;
                }
                if (i == bare_agg && st->hit) rp = ix[lo + x];
            }
        }
        sc->done = true;
        *any = true;
        *rowpos = rp;
        return true;
    }
    if (bare_agg < 0) { /* one after the other */
        if (!ix && hi > n) hi = n; /* (scan_next ends there too) */
        for (size_t x = lo; ix && x < hi; x++) {
            if (ix[x] >= n) hi = x;
        }
        for (int i = 0; i < nagg && *ok; i++) {
            if (cols[i] < 0) states[i].count += (int64_t)(hi - lo);
            else *ok = one_agg_any(&states[i], kinds[i], calls[i], &view[i], cols[i], t, ix, lo, hi, ctx);
        }
        sc->done = true;
        *any = *ok && hi > lo;
        *rowpos = hi > lo ? (ix ? ix[lo] : lo) : 0;
        return true;
    }
    for (size_t x = lo; x < hi; x++) {
        size_t p = ix ? ix[x] : x;
        if (p >= n) break; /* (scan_next ends there too) */
        if (ix && x + 16 < hi && ix[x + 16] < n) prefetch_copies(view, cols, nagg, ix[x + 16]);
        if (!step_row(states, kinds, calls, cols, view, nagg, t, p, ctx)) {
            *ok = false;
            sc->done = true;
            return true;
        }
        /* the row bare columns read: as select_grouped */
        if (first || (bare_agg >= 0 && states[bare_agg].hit)) rp = p;
        first = false;
    }
    sc->done = true;
    *any = !first;
    *rowpos = rp;
    return true;
}

/* ---- ORDER BY a numeric column LIMIT k from its copy ---- */

typedef struct TopKey {
    bool real; /* the non-NULL values are reals (else integers) */
    bool desc;
} TopKey;

/* a better than b in ORDER BY order (both non-NULL; ints or reals, as tk). */
static inline bool key_better(const TopKey *tk, int64_t a, int64_t b) {
    if (tk->real) {
        double x, y;
        memcpy(&x, &a, sizeof x);
        memcpy(&y, &b, sizeof y);
        return tk->desc ? x > y : x < y;
    }
    return tk->desc ? a > b : a < b;
}

/* Max-heap of the k best keys (worst on top). */
static void key_down(const TopKey *tk, int64_t *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, w = i;
        if (l < n && key_better(tk, h[w], h[l])) w = l;
        if (r < n && key_better(tk, h[w], h[r])) w = r;
        if (w == i) return;
        int64_t x = h[i];
        h[i] = h[w];
        h[w] = x;
        i = w;
    }
}

bool scan_col_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k) {
    const SourceList *sl = sc->sl;
    if (sl->n != 1 || sc->done || sc->started || sc->ix || sc->narrowed || sc->reverse || s->distinct ||
        s->norder < 1 || k <= 0 || !colcache_on())
        return true;
    Table *t = sl->src[0].t;
    const Db *db = sc->ctx->db;
    if (t->fts || t->gen || t->stream || (db && (db->plan || db->dry))) return true;
    size_t n = t->rows.len;
    if (n < 4096 || (size_t)k > n / 16 || n >= CC_UNDECIDED) return true;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    if (!e || e->kind != EX_COLUMN || e->depth != 0 || e->col < 0 || e->col >= t->ncols || e->col == t->ipk || e->coll) return true;
    if (colidx_of(t, e->col)) return true; /* (an index walk gives the order) */
    /* the rows WHERE keeps: all, or those a WHERE of numeric terms passes */
    const uint32_t *pos = NULL;
    size_t m = n;
    if (s->where) {
        NumTerm nt[8];
        bool every;
        int nk = colcache_terms(sc->ctx, s->where, t, 0, nt, 8, &every);
        if (nk <= 0 || !every) return true;
        uint32_t *fp = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * (n + 1));
        m = colcache_filter(t, nt, nk, 0, n, false, fp);
        if (m == (size_t)-1) return true;
        if (!colcache_settle(sc->ctx, s->where, t, fp, &m)) return true;
        pos = fp;
        if (m <= (size_t)k) return true;
    }
    ColView v;
    if (!colcache_views(t, &e->col, 1, &v)) return true;
    TopKey tk = {false, s->order[0].desc};
    bool nulls_first = s->order[0].nulls == 1 || (s->order[0].nulls == 0 && !tk.desc);
    size_t nnull = 0, nint = 0, nreal = 0;
    for (size_t x = 0; x < m && !pos; x++) { /* (a loop of its own: SIMD) */
        nnull += v.kind[x] == 0;
        nint += v.kind[x] == 1;
        nreal += v.kind[x] == 2;
    }
    for (size_t x = 0; x < m && pos; x++) {
        nnull += v.kind[pos[x]] == 0;
        nint += v.kind[pos[x]] == 1;
        nreal += v.kind[pos[x]] == 2;
    }
    if (nnull + nint + nreal != m || (nint && nreal)) return true; /* (text, blobs or mixed numbers: the sorter) */
    tk.real = nreal > 0;
    size_t want = (size_t)k, bound = (size_t)k * 4 + 1024;
    if (nulls_first) {
        if (nnull >= want) return true; /* (the NULLs fill it: their order is the scan's anyway) */
        want -= nnull;
    } else if (nint + nreal <= want) {
        return true;
    }
    /* the want-th best non-NULL key */
    int64_t *h = arena_alloc_raw(sc->ctx->arena, sizeof(int64_t) * (want + 1));
    size_t nh = 0, lo = 0, hi = m - 1;
    while (lo < hi && !v.kind[pos ? pos[lo] : lo]) lo++;
    while (hi > lo && !v.kind[pos ? pos[hi] : hi]) hi--;
    /* (from the better end: ORDER BY time DESC of rows that came in time order
     * would replace one in the heap for every row) */
    const bool back = key_better(&tk, v.iv[pos ? pos[hi] : hi], v.iv[pos ? pos[lo] : lo]);
    for (size_t i = 0; i < m; i++) {
        const size_t x = back ? m - 1 - i : i, p = pos ? pos[x] : x;
        if (!v.kind[p]) continue;
        int64_t key = v.iv[p];
        if (nh < want) {
            h[nh++] = key;
            if (nh == want) {
                for (size_t j = want / 2; j-- > 0;) key_down(&tk, h, want, j);
            }
        } else if (key_better(&tk, key, h[0])) {
            h[0] = key;
            key_down(&tk, h, want, 0);
        }
    }
    int64_t cut = h[0];
    /* the candidates: keys at least as good as the cut (ties all in), and
     * the NULLs when they come first */
    uint32_t *cand = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * (bound + 1));
    size_t nc = 0;
    for (size_t x = 0; x < m; x++) {
        size_t p = pos ? pos[x] : x;
        bool in = v.kind[p] ? !key_better(&tk, cut, v.iv[p]) : nulls_first;
        if (!in) continue;
        if (nc == bound) return true; /* (many ties: the plain scan) */
        cand[nc++] = (uint32_t)p;
    }
    sc->ix = cand;
    sc->ix_n = nc;
    sc->next = 0;
    sc->narrowed = true;
    return true;
}
