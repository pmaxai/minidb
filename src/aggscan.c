/* Aggregates read from column copies: see agg_scan_copies in exec_int.h. */
#include <string.h>

#include "aggregate.h"
#include "colcache.h"
#include "colexpr.h"
#include "colindex.h"
#include "exec_int.h"

enum { AGG_COPIES_MAX = 16, AGG_COPIES_MIN_ROWS = 32 };

/* count, sum, total, avg, min or max of one value. */
static bool plain_call(const Expr *call, AggKind kind) {
    return (kind == AGG_COUNT || kind == AGG_SUM || kind == AGG_TOTAL || kind == AGG_AVG || kind == AGG_MIN || kind == AGG_MAX) &&
           !call->distinct && !call->nagg_order && call->nargs == 1;
}

/* The argument column of call when the fast loop can take it from a copy
 * (-1: count(*)); -2 when the call needs the general path. */
static int arg_col(const Expr *call, AggKind kind, const Table *t) {
    if (kind == AGG_COUNT_STAR) return -1;
    if (!plain_call(call, kind)) return -2;
    const Expr *a = call->args[0];
    if (a->kind != EX_COLUMN || a->depth != 0 || a->col < 0 || a->col >= t->ncols) return -2;
    if (t->cols[a->col].coll) return -2; /* (text min/max by prefixes are BINARY) */
    return a->col;
}

/* agg_step_value for an integer input where it is plain, inline: count,
 * sum/total/avg while the sum is still an exact integer, min/max against
 * an integer (as agg_add). False: the general step must take it. */
static inline bool int_step(AggState *st, AggKind kind, int64_t x) {
    switch (kind) {
    case AGG_COUNT: st->count++; return true;
    case AGG_SUM:
    case AGG_TOTAL:
    case AGG_AVG: {
        int64_t sum;
        if (st->approx || __builtin_add_overflow(st->isum, x, &sum)) return false;
        st->isum = sum;
        st->count++;
        return true;
    }
    case AGG_MIN:
    case AGG_MAX:
        if (st->count == 0) {
            st->count = 1;
            st->best = v_int(x);
            st->hit = true;
            return true;
        }
        if (st->best.type != VT_INT) return false;
        st->count++;
        st->hit = kind == AGG_MIN ? x < st->best.u.i : x > st->best.u.i;
        if (st->hit) st->best.u.i = x;
        return true;
    default: return false;
    }
}

/* value_compare of two texts (byte order, then length). */
static inline int text_cmp(const char *a, uint32_t an, const char *b, uint32_t bn) {
    uint32_t n = an < bn ? an : bn;
    if (n > 16) {
        int c = memcmp(a, b, n);
        if (c) return c < 0 ? -1 : 1;
    } else {
        for (uint32_t i = 0; i < n; i++) {
            if (a[i] != b[i]) return (unsigned char)a[i] < (unsigned char)b[i] ? -1 : 1;
        }
    }
    return (an > bn) - (an < bn);
}

/* The prefix of the text a min/max state holds, kept per group while
 * that text stays its best. */
typedef struct TextBest {
    const char *s;
    uint32_t n;
    uint64_t pre;
} TextBest;

/* Aggregate kind's step for row p, its argument (column col) read from
 * the copy w where it is a number or text. False on an error (in
 * ctx->err). */
static inline __attribute__((always_inline)) bool step_one_at(AggState *st, AggKind kind, Expr *call,
                                                              const ColView *w, size_t q, const Table *t, int col,
                                                              size_t p, EvalCtx *ctx, TextBest *tb) {
    uint8_t k = w->kind[q];
    if (k == 1 && int_step(st, kind, w->iv[q])) return true;
    if (k == 2 && (kind == AGG_SUM || kind == AGG_TOTAL || kind == AGG_AVG) && st->approx) {
        /* fast_step's real input to an approximate sum (arg_col took no
         * DISTINCT or ORDER BY) */
        double d;
        memcpy(&d, &w->iv[q], sizeof d);
        st->count++;
        st->overflow = false;
        agg_kbn_step(st, d);
        return true;
    }
    if (k == 4) { /* text */
        if (kind == AGG_COUNT) {
            st->count++;
            return true;
        }
        if ((kind == AGG_MIN || kind == AGG_MAX) && st->count && st->best.type == VT_TEXT) {
            /* fast_step's min/max: most rows are decided by the prefixes */
            uint64_t a = (uint64_t)w->iv[q], b;
            if (tb && tb->s == st->best.u.s && tb->n == st->best.n) {
                b = tb->pre;
            } else {
                b = text_prefix(st->best.u.s, st->best.n);
                if (tb) *tb = (TextBest){st->best.u.s, st->best.n, b};
            }
            const Value *rv = NULL;
            int c;
            if (a != b) {
                c = a < b ? -1 : 1;
            } else {
                rv = &t->rows.items[p]->vals[col];
                c = text_cmp(rv->u.s, rv->n, st->best.u.s, st->best.n);
            }
            st->count++;
            st->hit = kind == AGG_MIN ? c < 0 : c > 0;
            if (st->hit) st->best = rv ? *rv : t->rows.items[p]->vals[col];
            return true;
        }
    }
    if (k == 0 && kind != AGG_MIN && kind != AGG_MAX) return true; /* NULL: skipped */
    Value v;
    switch (k) {
    case 0: v = v_null(); break;
    case 1: v = v_int(w->iv[q]); break;
    case 2: {
        double d;
        memcpy(&d, &w->iv[q], sizeof d);
        v = v_real(d);
        break;
    }
    default: v = t->rows.items[p]->vals[col]; break;
    }
    return agg_step_value(st, kind, call, ctx, v);
}

static inline __attribute__((always_inline)) bool step_one(AggState *st, AggKind kind, Expr *call, const ColView *w,
                                                           const Table *t, int col, size_t p, EvalCtx *ctx,
                                                           TextBest *tb) {
    return step_one_at(st, kind, call, w, p, t, col, p, ctx, tb);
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

/* The checks both copy paths share: one table scanned in scan_next's
 * order without a WHERE left to test (or one the copies decide: *ixp
 * lists its rows), simple aggregates (cols: their
 * argument columns) whose copies are cheap to read (view), the copies of
 * the nk key columns kcols too (into kviews), and the rows
 * as lo … hi (positions, or indexes into *ixp). */
static bool copy_setup(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int *cols,
                       ColView *view, const int *kcols, int nk, ColView *kviews, const uint32_t **ixp, size_t *lo,
                       size_t *hi, OrdView *ord, bool *ordered) {
    const SourceList *sl = sc->sl;
    if (sl->n != 1 || nagg > AGG_COPIES_MAX || !colcache_on()) return false;
    if (sc->reverse || sc->started || sc->done) return false;
    Table *t = sl->src[0].t;
    const Db *db = sc->ctx->db;
    if (t->fts || t->stream || (db && (db->plan || db->dry))) return false;
    const ColExpr *made[AGG_COPIES_MAX], *kmade[2] = {NULL, NULL}; /* arguments and keys that are computed */
    bool any_made = false;
    for (int i = 0; i < nagg; i++) {
        cols[i] = arg_col(calls[i], kinds[i], t);
        made[i] = NULL;
        if (cols[i] != -2) continue;
        if (t->rows.len < AGG_COPIES_MIN_ROWS * 8 || !plain_call(calls[i], kinds[i])) return false;
        made[i] = colexpr_of(sc->ctx, calls[i]->args[0], t);
        if (!made[i] || made[i]->text == -2) return false;
        cols[i] = made[i]->text < 0 ? 0 : made[i]->text;
        any_made = true;
    }
    for (int k = 0; k < nk; k++) {
        if (kcols[k] >= 0) continue;
        kmade[k] = t->rows.len < AGG_COPIES_MIN_ROWS * 8 ? NULL : colexpr_of(sc->ctx, s->group[k], t);
        if (!kmade[k] || kmade[k]->text != -1) return false;
        any_made = true;
    }
    /* the rows scan_next would yield, in its order */
    *ixp = sc->ix;
    *lo = 0, *hi = t->rows.len;
    if (s->where && !sc->exact) {
        /* a WHERE of `col op number` terms only (cc scan): the positions
         * the column copies pass, unless a value is not a number there */
        if (!sc->cc_n || sc->ix || sc->narrowed || t->rows.len >= CC_UNDECIDED) return false;
        NumTerm nt[8];
        bool every;
        int k = colcache_terms(sc->ctx, s->where, t, nt, 8, &every);
        if (k <= 0 || !every) return false;
        uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * (t->rows.len + 1));
        size_t m = colcache_filter(t, nt, k, 0, t->rows.len, false, pos);
        if (m == (size_t)-1) return false;
        if (!colcache_settle(sc->ctx, s->where, t, pos, &m)) return false;
        *ixp = pos;
        *hi = m;
    } else if (sc->ix) {
        *hi = sc->ix_n;
    } else if (sc->narrowed) {
        *lo = sc->next, *hi = sc->end < t->rows.len ? sc->end : t->rows.len;
    }
    if (*hi < *lo + AGG_COPIES_MIN_ROWS) return false;
    if (any_made) { /* (for every row of the table) */
        if ((*hi - *lo) * 2 < t->rows.len) return false;
        for (int i = 0; i < nagg; i++) {
            if (made[i] && !colexpr_view(sc->ctx, made[i], t, &view[i])) return false;
        }
        for (int k = 0; k < nk; k++) {
            if (kmade[k] && !colexpr_view(sc->ctx, kmade[k], t, &kviews[k])) return false;
        }
    }
    /* the whole table: every row would be read anyway, so the copies are
     * brought up to date at once, in one pass */
    if (!*ixp && *lo == 0 && *hi == t->rows.len) {
        int want[AGG_COPIES_MAX + 2], slot[AGG_COPIES_MAX + 2], nw = 0;
        ColView got[AGG_COPIES_MAX + 2];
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
        return true;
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
    return all;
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

bool agg_scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                     AggState *states, size_t *rowpos, bool *any, bool *ok) {
    *ok = true;
    *any = false;
    int cols[AGG_COPIES_MAX];
    ColView view[AGG_COPIES_MAX];
    size_t lo = 0, hi = 0;
    const uint32_t *ix = NULL;
    OrdView ord[AGG_COPIES_MAX];
    bool ordered = false;
    if (s->ngroup || nagg < 1 || !copy_setup(sc, s, calls, kinds, nagg, cols, view, NULL, 0, NULL, &ix, &lo, &hi, ord, &ordered))
        return false;
    Table *t = sc->sl->src[0].t;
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

/* GROUP BY's key from the copy of column col: the value (op 0), or
 * value % c / value / c (op OP_MOD / OP_DIV) with an integer c > 0 (no
 * NULL, no overflow: the same integers eval_expr gives). */
static bool key_form(const Expr *e, const Table *t, int *col, int *op, int64_t *c) {
    const Expr *x = e;
    *op = 0;
    *c = 1;
    if (e->kind == EX_BINARY && (e->op == OP_MOD || e->op == OP_DIV)) {
        const Expr *b = e->b;
        if (b->kind != EX_LITERAL || b->lit.type != VT_INT || b->lit.u.i <= 0) return false;
        *op = e->op;
        *c = b->lit.u.i;
        x = e->a;
    }
    if (x->kind != EX_COLUMN || x->depth != 0 || x->col < 0 || x->col >= t->ncols) return false;
    *col = x->col;
    return true;
}

enum { DIRECT_MAX = 1 << 16 };


/* Aggregate i (kind, argument column col with copy w) over the rows lo …
 * hi, row x in group gid[x − lo]; track: it is bare_agg (its new values
 * move the group's row); tb: per group (min/max of text). False on an
 * error. */
static inline __attribute__((always_inline)) bool agg_pass(AggKind kind, int i, bool track, Expr *call,
                                                           const ColView *w, int col, const Table *t,
                                                           const uint32_t *ix, size_t lo, size_t hi,
                                                           const uint32_t *gid, AggState **gst, GroupOut *g,
                                                           TextBest *tb, EvalCtx *ctx) {
    for (size_t x = lo; x < hi; x++) {
        size_t p = ix ? ix[x] : x;
        if (ix && x + 16 < hi) {
            __builtin_prefetch(&w->kind[ix[x + 16]]);
            __builtin_prefetch(&w->iv[ix[x + 16]]);
        }
        uint32_t gi = gid[x - lo];
        AggState *st = &gst[gi][i];
        if (!step_one(st, kind, call, w, t, col, p, ctx, tb ? &tb[gi] : NULL)) return false;
        if (track && st->hit) g[gi].rowpos = p;
    }
    return true;
}

/* agg_pass with the kind and whether rows are listed as constants: one
 * specialised loop each. */
static bool agg_pass_any(AggKind kind, int i, bool track, Expr *call, const ColView *w, int col, const Table *t,
                         const uint32_t *ix, size_t lo, size_t hi, const uint32_t *gid, AggState **gst, GroupOut *g,
                         TextBest *tb, EvalCtx *ctx) {
#define PASS(K) (ix ? agg_pass(K, i, track, call, w, col, t, ix, lo, hi, gid, gst, g, tb, ctx) \
                    : agg_pass(K, i, track, call, w, col, t, NULL, lo, hi, gid, gst, g, tb, ctx))
    switch (kind) {
    case AGG_COUNT: return PASS(AGG_COUNT);
    case AGG_SUM: return PASS(AGG_SUM);
    case AGG_TOTAL: return PASS(AGG_TOTAL);
    case AGG_AVG: return PASS(AGG_AVG);
    case AGG_MIN: return PASS(AGG_MIN);
    default: return PASS(AGG_MAX);
    }
#undef PASS
}

/* A text's hash for grouping (8 bytes at a time, multiply-xorshift). */
static inline uint64_t text_hash(const char *s, uint32_t n) {
    uint64_t h = 0x9E3779B97F4A7C15ull ^ n;
    uint32_t i = 0;
    for (; i + 8 <= n; i += 8) {
        uint64_t w;
        memcpy(&w, s + i, 8);
        h = (h ^ w) * 0xbf58476d1ce4e5b9ull;
        h ^= h >> 31;
    }
    if (i < n) {
        uint64_t w = 0;
        memcpy(&w, s + i, n - i);
        h = (h ^ w) * 0x94d049bb133111ebull;
        h ^= h >> 29;
    }
    return h;
}

/* Pass 1 for a text key (column kcol, every value text, compared byte by
 * byte as distinct_key does): the group of each row x into gid[x − lo],
 * new groups appended to *g (key: the first row's text). *hi stops at a
 * position past the table's end. False when a key is not text (the
 * general loop decides then). */
static bool text_groups(const Table *t, int kcol, const ColView *kv, const uint32_t *ix, size_t lo, size_t *hi,
                        Arena *a, int nagg, uint32_t *gid, GroupOut **g, size_t *ng) {
    size_t n = t->rows.len, cap = 64, used = 0, gcap = 0;
    uint64_t *hs = xmalloc(sizeof(uint64_t) * cap);
    uint32_t *gs = xcalloc(cap, sizeof(uint32_t)); /* group + 1, 0 = empty */
    bool fits = true;
    for (size_t x = lo; x < *hi; x++) {
        size_t p = ix ? ix[x] : x;
        if (p >= n) {
            *hi = x;
            break;
        }
        if (kv->kind[p] != 4) {
            fits = false;
            break;
        }
        if (x + 8 < *hi) {
            size_t q = ix ? ix[x + 8] : x + 8;
            if (q < n) __builtin_prefetch(&t->rows.items[q]->vals[kcol]);
        }
        Value v = t->rows.items[p]->vals[kcol];
        uint64_t h = text_hash(v.u.s, v.n);
        if (used * 2 >= cap) {
            size_t ncap = cap * 2;
            uint64_t *nh = xmalloc(sizeof(uint64_t) * ncap);
            uint32_t *nn = xcalloc(ncap, sizeof(uint32_t));
            for (size_t i = 0; i < cap; i++) {
                if (!gs[i]) continue;
                size_t j = (size_t)(hs[i] >> 20) & (ncap - 1);
                while (nn[j]) j = (j + 1) & (ncap - 1);
                nh[j] = hs[i];
                nn[j] = gs[i];
            }
            free(hs);
            free(gs);
            hs = nh, gs = nn, cap = ncap;
        }
        size_t j = (size_t)(h >> 20) & (cap - 1);
        for (; gs[j]; j = (j + 1) & (cap - 1)) {
            const Value *k = &(*g)[gs[j] - 1].key;
            if (hs[j] == h && k->n == v.n && (v.n == 0 || memcmp(k->u.s, v.u.s, v.n) == 0)) break;
        }
        if (!gs[j]) {
            if (*ng == gcap) {
                gcap = gcap ? 2 * gcap : 64;
                *g = xrealloc(*g, sizeof **g * gcap);
            }
            (*g)[*ng] = (GroupOut){v, arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1)), p, v_null()};
            hs[j] = h;
            gs[j] = (uint32_t)++*ng;
            used++;
        }
        gid[x - lo] = gs[j] - 1;
    }
    free(hs);
    free(gs);
    return fits;
}

/* x % c, x / c (c > 0) or x, as key_form describes the key. */
static inline int64_t key_of(int64_t x, int op, int64_t c, double rc) {
    return op == OP_MOD ? mod_by_recip(x, c, rc) : op == OP_DIV ? x / c : x;
}

/* Pass 1 for two integer keys (kv[0..1], forms op/c): the group of each
 * row x into gid[x − lo], new groups appended to *g; open addressing on
 * the pair. *hi stops at a position past the table's end. False when a
 * key value is not an integer (the general loop decides then). */
static bool pair_groups(const Table *t, const ColView *kv, const int *op, const int64_t *c, const uint32_t *ix,
                        size_t lo, size_t *hi, Arena *a, int nagg, uint32_t *gid, GroupOut **g, size_t *ng) {
    size_t n = t->rows.len, cap = 64, used = 0, gcap = 0;
    int64_t *k1 = xmalloc(sizeof(int64_t) * cap), *k2 = xmalloc(sizeof(int64_t) * cap);
    uint32_t *gs = xcalloc(cap, sizeof(uint32_t)); /* group + 1, 0 = empty */
    double rc0 = 1.0 / (double)c[0], rc1 = 1.0 / (double)c[1];
    bool fits = true;
    for (size_t x = lo; x < *hi; x++) {
        size_t p = ix ? ix[x] : x;
        if (p >= n) {
            *hi = x;
            break;
        }
        if (kv[0].kind[p] != 1 || kv[1].kind[p] != 1) {
            fits = false;
            break;
        }
        int64_t a0 = key_of(kv[0].iv[p], op[0], c[0], rc0), a1 = key_of(kv[1].iv[p], op[1], c[1], rc1);
        if (used * 2 >= cap) {
            size_t ncap = cap * 2;
            int64_t *n1 = xmalloc(sizeof(int64_t) * ncap), *n2 = xmalloc(sizeof(int64_t) * ncap);
            uint32_t *nn = xcalloc(ncap, sizeof(uint32_t));
            for (size_t i = 0; i < cap; i++) {
                if (!gs[i]) continue;
                uint64_t h = ((uint64_t)k1[i] * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)k2[i] * 0xC2B2AE3D27D4EB4Full);
                size_t j = (size_t)(h >> 32) & (ncap - 1);
                while (nn[j]) j = (j + 1) & (ncap - 1);
                n1[j] = k1[i], n2[j] = k2[i], nn[j] = gs[i];
            }
            free(k1);
            free(k2);
            free(gs);
            k1 = n1, k2 = n2, gs = nn, cap = ncap;
        }
        uint64_t h = ((uint64_t)a0 * 0x9E3779B97F4A7C15ull) ^ ((uint64_t)a1 * 0xC2B2AE3D27D4EB4Full);
        size_t j = (size_t)(h >> 32) & (cap - 1);
        while (gs[j] && !(k1[j] == a0 && k2[j] == a1)) j = (j + 1) & (cap - 1);
        if (!gs[j]) {
            if (*ng == gcap) {
                gcap = gcap ? 2 * gcap : 64;
                *g = xrealloc(*g, sizeof **g * gcap);
            }
            (*g)[*ng] = (GroupOut){v_int(a0), arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1)), p, v_int(a1)};
            k1[j] = a0, k2[j] = a1;
            gs[j] = (uint32_t)++*ng;
            used++;
        }
        gid[x - lo] = gs[j] - 1;
    }
    free(k1);
    free(k2);
    free(gs);
    return fits;
}

bool group_scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                       Arena *a, GroupOut **out, size_t *nout, bool *ok) {
    *ok = true;
    *out = NULL;
    *nout = 0;
    int cols[AGG_COPIES_MAX], kcols[2], ops[2];
    int64_t cs[2];
    ColView view[AGG_COPIES_MAX], kvs[2];
    size_t lo = 0, hi = 0;
    if (s->ngroup < 1 || s->ngroup > 2) return false;
    for (int k = 0; k < s->ngroup; k++) {
        if (!key_form(s->group[k], sc->sl->src[0].t, &kcols[k], &ops[k], &cs[k])) kcols[k] = -1, ops[k] = 0, cs[k] = 1; /* (computed: copy_setup) */
    }
    const uint32_t *ix = NULL;
    if (!copy_setup(sc, s, calls, kinds, nagg, cols, view, kcols, s->ngroup, kvs, &ix, &lo, &hi, NULL, NULL)) return false;
    Table *t = sc->sl->src[0].t;
    size_t n = t->rows.len;
    int kcol = kcols[0], op = ops[0];
    int64_t c = cs[0];
    ColView kv = kvs[0];
    /* pass 1, the group of every row: key → group + 1 in a direct table
     * for col % c (keys within ±(c − 1)), else by open addressing (load
     * ≤ 1/2) */
    bool direct = op == OP_MOD && c <= DIRECT_MAX;
    uint32_t *dmap = direct ? xcalloc((size_t)(2 * c - 1), sizeof(uint32_t)) : NULL;
    size_t icap = 0, iused = 0;
    int64_t *ikeys = NULL;
    uint32_t *igrp = NULL;
    GroupOut *g = NULL;
    size_t ng = 0, gcap = 0;
    uint32_t *gid = xmalloc(sizeof(uint32_t) * (hi - lo + 1));
    double rc = 1.0 / (double)c;
    bool fits = true;
    size_t p0 = ix ? (lo < hi ? ix[lo] : n) : lo;
    bool textkey = s->ngroup == 1 && op == 0 && p0 < n && kv.kind[p0] == 4, pair = s->ngroup == 2;
    if (textkey) fits = text_groups(t, kcol, &kv, ix, lo, &hi, a, nagg, gid, &g, &ng);
    if (pair) fits = pair_groups(t, kvs, ops, cs, ix, lo, &hi, a, nagg, gid, &g, &ng);
    textkey = textkey || pair; /* (the one-integer-key loop below is skipped) */
    for (size_t x = lo; !textkey && x < hi; x++) {
        size_t p = ix ? ix[x] : x;
        if (ix && x + 16 < hi) __builtin_prefetch(&kv.iv[ix[x + 16]]);
        if (p >= n) { /* (scan_next ends there too) */
            hi = x;
            break;
        }
        if (kv.kind[p] != 1) { /* NULLs, reals and text group as eval_expr and distinct_key decide */
            fits = false;
            break;
        }
        int64_t v = kv.iv[p], key = op == OP_MOD ? mod_by_recip(v, c, rc) : op == OP_DIV ? v / c : v;
        uint32_t *slot;
        if (direct) {
            slot = &dmap[key + (c - 1)];
        } else {
            if (iused * 2 >= icap) {
                size_t ncap = icap ? icap * 2 : 64;
                int64_t *nk = xmalloc(sizeof(int64_t) * ncap);
                uint32_t *nn = xcalloc(ncap, sizeof(uint32_t));
                for (size_t i = 0; i < icap; i++) {
                    if (!igrp[i]) continue;
                    size_t j = (size_t)(((uint64_t)ikeys[i] * 0x9E3779B97F4A7C15ull) >> 32) & (ncap - 1);
                    while (nn[j]) j = (j + 1) & (ncap - 1);
                    nk[j] = ikeys[i];
                    nn[j] = igrp[i];
                }
                free(ikeys);
                free(igrp);
                ikeys = nk, igrp = nn, icap = ncap;
            }
            size_t j = (size_t)(((uint64_t)key * 0x9E3779B97F4A7C15ull) >> 32) & (icap - 1);
            while (igrp[j] && ikeys[j] != key) j = (j + 1) & (icap - 1);
            if (!igrp[j]) ikeys[j] = key, iused++;
            slot = &igrp[j];
        }
        if (!*slot) {
            if (ng == gcap) {
                gcap = gcap ? 2 * gcap : 64;
                g = xrealloc(g, sizeof *g * gcap);
            }
            g[ng] = (GroupOut){v_int(key), arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1)), p, v_null()};
            *slot = (uint32_t)++ng;
        }
        gid[x - lo] = *slot - 1;
    }
    free(dmap);
    free(ikeys);
    free(igrp);
    if (!fits) { /* the general loop: nothing was read (the groups' states are arena memory) */
        free(gid);
        free(g);
        return false;
    }
    /* then each aggregate over all rows (a small loop per kind); the bare
     * columns' row: the group's first, or where bare_agg last took a new
     * value (as select_grouped) */
    AggState **gst = xmalloc(sizeof(AggState *) * (ng + 1));
    for (size_t j = 0; j < ng; j++) gst[j] = g[j].states;
    EvalCtx *ctx = sc->ctx;
    for (int i = 0; i < nagg && *ok; i++) {
        if (cols[i] < 0) {
            for (size_t x = lo; x < hi; x++) gst[gid[x - lo]][i].count++;
            continue;
        }
        TextBest *tb = kinds[i] == AGG_MIN || kinds[i] == AGG_MAX ? xcalloc(ng + 1, sizeof(TextBest)) : NULL;
        if (!agg_pass_any(kinds[i], i, i == bare_agg, calls[i], &view[i], cols[i], t, ix, lo, hi, gid, gst, g, tb, ctx))
            *ok = false;
        free(tb);
    }
    free(gst);
    free(gid);
    sc->done = true;
    *out = g;
    *nout = ng;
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
        int nk = colcache_terms(sc->ctx, s->where, t, nt, 8, &every);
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
