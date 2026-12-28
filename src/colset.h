/* The integers of a column as bits, or its texts as a hash table (textset.h),
 * for semi-joins and anti-joins over the column copies (coltree.h):
 *
 *   x IN (SELECT t.col FROM t WHERE …),  [NOT] EXISTS (SELECT … FROM t
 *   WHERE t.col = x AND …)
 *
 * test a block of rows by them, instead of a lookup per row or a hash table of
 * all values. The set of a whole column stays with its copy until the table
 * changes (ColCache.set). */
#ifndef MINIDB_COLSET_H
#define MINIDB_COLSET_H

#include "coltree_int.h"

struct EvalCtx;
struct Table;

typedef struct ColSet {
    uint64_t at;        /* Table.version + 1 it was made at (0: never) */
    bool other;         /* neither only integers and NULLs that lie close together, nor only texts and NULLs */
    bool null, none;    /* a NULL is among them; there are no values at all */
    int64_t ends[2];    /* the least and the greatest */
    size_t n;           /* how many different ones (whole sets) */
    uint64_t *bits;     /* from the least on */
    struct TextSet *held; /* or the texts */
} ColSet;

/* The values of column col in the rows of t for which `rest` holds (NULL: in
 * all) as a list, for about so many rows to be tested by it: what sub asks
 * for, which keeps them. False: they are no integers close together, `rest` is
 * not for the copies, or it does not pay. */
bool colset_list(struct EvalCtx *ctx, struct Select *sub, struct Table *t, int col, const struct Expr *rest, size_t rows, TreeList *l);
/* w, x IN (SELECT …): the column of one table that the subquery gives as it
 * stands (in, *t), under its WHERE only; NULL: not so. */
const struct Expr *colset_in(struct EvalCtx *ctx, const struct Expr *w, struct Table **t);
/* May sub, which reads t alone, be answered by a set at all now? */
bool colset_may(const struct EvalCtx *ctx, const struct Select *sub, const struct Table *t);
/* Do values of these affinities compare as they are? */
bool colset_alike(int a, int b);
/* w's subquery gives more than max different values: told by a set, without a run. */
bool colset_over(struct EvalCtx *ctx, const struct Expr *w, size_t max);
/* The different integers of w's subquery, ascending, then a NULL if there are any
 * (in ctx->arena): told by a set, without a run; NULL: they are not. */
struct Value *colset_values(struct EvalCtx *ctx, const struct Expr *w, size_t *n);
void colset_free(ColSet *s);

#endif
