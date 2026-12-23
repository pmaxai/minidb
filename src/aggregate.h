/* Aggregate functions (count, sum, total, avg, min, max, group_concat,
 * string_agg), with DISTINCT and ORDER BY inside the call.
 *
 * Ownership: AggState lives in the statement arena; agg_free() releases the
 * heap hash set used by DISTINCT aggregates. Results go to the arena. */
#ifndef MINIDB_AGGREGATE_H
#define MINIDB_AGGREGATE_H

#include "eval.h"
#include "hashmap.h"

typedef enum { AGG_NONE = 0, AGG_COUNT, AGG_COUNT_STAR, AGG_SUM, AGG_TOTAL, AGG_AVG,
               AGG_MIN, AGG_MAX, AGG_GROUP_CONCAT, AGG_JSON_ARRAY, AGG_JSON_OBJECT } AggKind;

typedef struct AggState {
    int64_t count;
    /* sum/total/avg as SQLite's SumCtx: an integer sum until a
     * non-integer input or an overflow (approx), then a Kahan-Babuska-
     * Neumaier sum rsum + rerr */
    int64_t isum;
    double rsum, rerr;
    bool approx;
    bool overflow;    /* integer overflow seen and no real input after it */
    Value best;       /* min/max */
    int coll;         /* min/max: the argument's collation (set by the steps) */
    bool hit;         /* min/max: the last step set best, or best is unset */
    char *buf;        /* group_concat */
    size_t len, cap;
    HashMap *seen;    /* DISTINCT (values that are not integers) */
    IntSet *iseen;    /* DISTINCT integers (and reals holding one) */
    BytesSet *tseen;  /* DISTINCT texts (their bytes stay in rows / the statement arena) */
    /* f(x ORDER BY k, …): inputs kept (statement arena) as entries of
     * 2 + nagg_order values (x, separator, keys) and fed in key order by
     * agg_final; not for count/min/max, whose result has no order */
    Value *ord;
    size_t nord, ord_cap;
} AggState;

/* SQLite's kahanBabuskaNeumaierStep (func.c): sum/total/avg's step for
 * a real input once the sum is approximate. */
static inline void agg_kbn_step(AggState *st, double r) {
    double s = st->rsum, t = s + r;
    if (__builtin_fabs(s) > __builtin_fabs(r)) st->rerr += (s - t) + r;
    else st->rerr += (r - t) + s;
    st->rsum = t;
}

/* Aggregate kind of a call, or AGG_NONE for scalar functions. */
AggKind aggregate_kind(const Expr *call);
/* Argument counts as SQLite (count 0–1 or *, group_concat 1–2,
 * string_agg 2, others 1; DISTINCT exactly 1); false + err otherwise. */
bool agg_check_args(const Expr *call, AggKind kind, DbError *err);
/* The first aggregate call in e (not inside a subquery or a window), or
 * NULL: WHERE may hold none, ORDER BY none unless the query aggregates. */
const Expr *agg_find(const Expr *e);
/* misuse_of_aggregate for an aggregate in WHERE (as SQLite at prepare,
 * even when no row is read); true if there is none. */
bool agg_check_where(const Expr *where, DbError *err);
bool agg_step(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx);
/* agg_step with the argument's value given (v = what call->args[0]
 * evaluates to for the row; not for count(*)). */
bool agg_step_value(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx, Value v);
/* May rows be taken out of the aggregate again (a window's frame that moves
 * on), in the order they were stepped? agg_unstep does it for the current
 * row, as SQLite's xInverse. */
bool agg_unsteps(AggKind kind, const Expr *call);
bool agg_unstep(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx);
bool agg_final(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx, Value *out);
/* The rows that went into from go into st, too, as if they came after its
 * own: count, sum, total, avg, min and max without DISTINCT. False: the
 * result would not be exact (sums that are not of integers alone). */
bool agg_merge(AggState *st, AggKind kind, const AggState *from);
void agg_free(AggState *st);

#endif
