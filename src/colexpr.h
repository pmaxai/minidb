/* The values of an expression for every row of a table, computed from the
 * column copies a block of rows at a time and laid out as a copy is
 * (ColView): numbers, + - * / %, abs(), CASE and FILTER conditions
 * (coltree.h), comparisons of two such expressions, AND, OR and NOT as 0 / 1,
 * coalesce(), the distance of a column's vectors to a fixed one and functions
 * of it. What a block's loops cannot do (a text in a sum, a comparison
 * of long texts) is evaluated for its row alone. For aggregates over whole
 * tables (aggscan.c), and for WHERE (scan_cc.c).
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
    struct ExprNode *dist[4]; /* its distances */
    int ndist;
} ColExpr;

/* NULL: not such an expression over t's columns. rows: for how many e is
 * about to be worked out otherwise (0: not known, or few; computed.h). */
const ColExpr *colexpr_of(EvalCtx *ctx, const Expr *e, Table *t, size_t rows);
/* The column whose copy has x's values as they are, or that of a computed
 * value (computed.h); -1: they are worked out. */
int colexpr_column(const ColExpr *x);
/* False: it cannot be had this way (nothing is reported). Of distances those
 * of the m rows ix lists are worked out (NULL: of all); what the view says of
 * the others means nothing then. */
bool colexpr_view(EvalCtx *ctx, const ColExpr *x, Table *t, const uint32_t *ix, size_t m, ColView *out);

/* Is every row's value a + b * distance, with a and b the row's own? Then *col,
 * *l2 and *q say of what, and it lies between the values that a lower and an
 * upper bound of the distance give. *strict: it is NULL without the distance. */
bool colexpr_linear(const ColExpr *x, int *col, bool *l2, Value *q, bool *strict);
/* colexpr_view with these in the place of the distances: by position, kinds 2 (0: NULL). */
bool colexpr_view_with(EvalCtx *ctx, const ColExpr *x, Table *t, const uint32_t *ix, size_t m, uint8_t *kinds, int64_t *distances, ColView *out);

/* x as a condition, block by block. NULL: it cannot be had. */
typedef struct ColCond ColCond;
ColCond *colexpr_cond(EvalCtx *ctx, const ColExpr *x, Table *t);
/* Of the ascending positions pos[0..m), all in one block of CC_B rows, those
 * for which it is true, with CC_UNDECIDED for whom WHERE has to tell (or who
 * had it); SIZE_MAX: not to be said (any more). */
size_t colexpr_pass(ColCond *c, uint32_t *pos, size_t m);

#endif
