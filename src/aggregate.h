/* Aggregate functions (count, sum, total, avg, min, max, group_concat).
 *
 * Ownership: AggState lives in the statement arena; agg_free() releases the
 * heap hash set used by DISTINCT aggregates. Results go to the arena. */
#ifndef MINIDB_AGGREGATE_H
#define MINIDB_AGGREGATE_H

#include "eval.h"
#include "hashmap.h"

typedef enum { AGG_NONE = 0, AGG_COUNT, AGG_COUNT_STAR, AGG_SUM, AGG_TOTAL, AGG_AVG,
               AGG_MIN, AGG_MAX, AGG_GROUP_CONCAT } AggKind;

typedef struct AggState {
    int64_t count;
    int64_t isum;
    double rsum;
    bool real;        /* saw a real value */
    bool overflow;    /* integer sum overflowed */
    Value best;       /* min/max */
    bool hit;         /* min/max: the last step set best, or best is unset */
    char *buf;        /* group_concat */
    size_t len, cap;
    HashMap *seen;    /* DISTINCT */
} AggState;

/* Aggregate kind of a call, or AGG_NONE for scalar functions. */
AggKind aggregate_kind(const Expr *call);
bool agg_step(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx);
bool agg_final(AggState *st, AggKind kind, const Expr *call, EvalCtx *ctx, Value *out);
void agg_free(AggState *st);

#endif
