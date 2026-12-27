/* What eval.c (expressions), evalin.c (IN, row values) and evaltest.c
 * (conditions) share. */
#ifndef MINIDB_EVAL_INT_H
#define MINIDB_EVAL_INT_H

#include "eval.h"

#define NO_AFFINITY (-1)

/* a and b as a comparison of values with the affinities fa and fb has them; */
void compare_affinity_of(EvalCtx *ctx, int fa, int fb, Value *a, Value *b);
/* … and compared under a collation. */
Value compare_coll(EvalCtx *ctx, OpKind op, Value a, Value b, int coll);

/* NOT v, if neg (NOT IN, NOT BETWEEN …). */
static inline Value negate_if(Value v, bool neg) {
    if (!neg || v.type == VT_NULL) return v;
    return v_int(!value_truth(v));
}

/* The row values l op r of n values (raff: the row that gives r's
 * affinities and collations instead, or NULL). */
bool row_compare(EvalCtx *ctx, OpKind op, const Expr *l, const Expr *r, int n, const Expr *raff, Value *out);
/* e: x [NOT] IN (…). */
bool eval_in(EvalCtx *ctx, const Expr *e, Value *out);

#endif
