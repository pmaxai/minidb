/* The values of an expression for every row of a table, computed from the
 * column copies a block of rows at a time and laid out as a copy is
 * (ColView): numbers, + - * / %, CASE and FILTER conditions (coltree.h),
 * comparisons as 0 / 1, coalesce(). What a block's loops cannot do (a text
 * in a sum, a comparison of long texts) is evaluated for its row alone.
 * For aggregates over whole tables (aggscan.c).
 *
 * Ownership: everything lives in the statement's or the run's arena. */
#ifndef MINIDB_COLEXPR_H
#define MINIDB_COLEXPR_H

#include "colcache.h"
#include "eval.h"

typedef struct ColExpr {
    const struct ExprNode *root;
    const Expr *e;
    int ncols, cols[8]; /* the columns it reads */
    int text;           /* its texts are this column's (their rows'), or -1: it has none */
} ColExpr;

/* NULL: not such an expression over t's columns. */
const ColExpr *colexpr_of(EvalCtx *ctx, const Expr *e, Table *t);
/* False: it cannot be had this way (nothing is reported). */
bool colexpr_view(EvalCtx *ctx, const ColExpr *x, Table *t, ColView *out);

#endif
