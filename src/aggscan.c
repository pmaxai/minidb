/* Aggregates read from column copies: see agg_scan_copies in exec_int.h. */
#include <string.h>

#include "aggregate.h"
#include "colcache.h"
#include "exec_int.h"

enum { AGG_COPIES_MAX = 16, AGG_COPIES_MIN_ROWS = 32 };

/* The argument column of call when the fast loop can take it from a copy
 * (-1: count(*)); -2 when the call needs the general path. */
static int arg_col(const Expr *call, AggKind kind, const Table *t) {
    if (kind == AGG_COUNT_STAR) return -1;
    if (kind != AGG_COUNT && kind != AGG_SUM && kind != AGG_TOTAL && kind != AGG_AVG && kind != AGG_MIN &&
        kind != AGG_MAX)
        return -2;
    if (call->distinct || call->nagg_order || call->nargs != 1) return -2;
    const Expr *a = call->args[0];
    if (a->kind != EX_COLUMN || a->depth != 0 || a->col < 0 || a->col >= t->ncols) return -2;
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

bool agg_scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                     AggState *states, size_t *rowpos, bool *any, bool *ok) {
    *ok = true;
    *any = false;
    const SourceList *sl = sc->sl;
    if (sl->n != 1 || s->ngroup || nagg < 1 || nagg > AGG_COPIES_MAX || !colcache_on()) return false;
    if ((s->where && !sc->exact) || sc->reverse || sc->cc_n || sc->started || sc->done) return false;
    Table *t = sl->src[0].t;
    const Db *db = sc->ctx->db;
    if (t->fts || (db && (db->plan || db->dry))) return false;
    int cols[AGG_COPIES_MAX];
    for (int i = 0; i < nagg; i++) {
        cols[i] = arg_col(calls[i], kinds[i], t);
        if (cols[i] == -2) return false;
    }
    /* the rows scan_next would yield, in its order */
    const uint32_t *ix = sc->ix;
    size_t lo = 0, hi = t->rows.len;
    if (ix) hi = sc->ix_n;
    else if (sc->narrowed) lo = sc->next, hi = sc->end < t->rows.len ? sc->end : t->rows.len;
    if (hi < lo + AGG_COPIES_MIN_ROWS) return false;
    ColView view[AGG_COPIES_MAX];
    for (int i = 0; i < nagg; i++) {
        if (cols[i] >= 0 && !colcache_view_cheap(t, cols[i], &view[i])) return false;
    }
    EvalCtx *ctx = sc->ctx;
    size_t n = t->rows.len, rp = 0;
    bool first = true;
    for (size_t x = lo; x < hi; x++) {
        size_t p = ix ? ix[x] : x;
        if (p >= n) break; /* (scan_next ends there too) */
        if (ix && x + 16 < hi && ix[x + 16] < n) { /* listed rows are spread over the copies */
            for (int i = 0; i < nagg; i++) {
                if (cols[i] < 0) continue;
                __builtin_prefetch(&view[i].kind[ix[x + 16]]);
                __builtin_prefetch(&view[i].iv[ix[x + 16]]);
            }
        }
        for (int i = 0; i < nagg; i++) {
            if (cols[i] < 0) {
                states[i].count++;
                continue;
            }
            const ColView *w = &view[i];
            uint8_t k = w->kind[p];
            if (k == 1 && int_step(&states[i], kinds[i], w->iv[p])) continue;
            if (k == 0 && kinds[i] != AGG_MIN && kinds[i] != AGG_MAX) continue; /* NULL: skipped */
            Value v;
            switch (k) {
            case 0: v = v_null(); break;
            case 1: v = v_int(w->iv[p]); break;
            case 2: {
                double d;
                memcpy(&d, &w->iv[p], sizeof d);
                v = v_real(d);
                break;
            }
            default: v = t->rows.items[p]->vals[cols[i]]; break;
            }
            if (!agg_step_value(&states[i], kinds[i], calls[i], ctx, v)) {
                *ok = false;
                sc->done = true;
                return true;
            }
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
