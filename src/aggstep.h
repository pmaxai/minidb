/* The steps of count, sum, total, avg, min and max of values read from
 * column copies, for the loops of aggscan.c and aggroups.c. */
#ifndef MINIDB_AGGSTEP_H
#define MINIDB_AGGSTEP_H

#include <string.h>

#include "aggregate.h"
#include "colcache.h"
#include "colexpr.h"
#include "exec_int.h"

enum { AGG_COPIES_MAX = 16, AGG_COPIES_MIN_ROWS = ROWS_FROM(32), AGG_KEYS_MAX = 4 };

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

/* The checks both files share: one table scanned in scan_next's
 * order without a WHERE left to test (or one the copies decide: *ixp
 * lists its rows), simple aggregates and count(DISTINCT x) (cols: their
 * argument columns) whose copies are cheap to read (view), the copies of
 * the nk key columns kcols too (into kviews), and the rows
 * as lo … hi (positions, or indexes into *ixp). */
bool agg_copy_setup(Scan *sc, const Expr *where, Expr *const *calls, const AggKind *kinds, int nagg, int *cols,
                    ColView *view, Expr *const *keys, int *kcols, int nk, ColView *kviews, const uint32_t **ixp, size_t *lo,
                    size_t *hi, OrdView *ord, bool *ordered);
/* count(DISTINCT x): by the numbers of x's values (groupkeys.h), not row by row. */
static inline bool counts_distinct(const Expr *call, AggKind kind) { return kind == AGG_COUNT && call->distinct && !call->nagg_order && call->nargs == 1; }

#endif
