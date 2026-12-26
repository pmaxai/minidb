/* Conditions made of several terms over the column copies (area
 * filter_scan, method columns): OR, NOT, BETWEEN, IN (constants, or a
 * subquery's values), IS NULL, `column % 2 = 0`, columns as truth values,
 * and AND within them. A NumTerm (colcache.h) that has a tree is such a
 * condition; the filters test it a block of rows at a time, by bytes that
 * say for each row whether it is true, false or not to be decided here
 * (none of them: NULL).
 *
 * Ownership: trees live in the statement arena. */
#ifndef MINIDB_COLTREE_H
#define MINIDB_COLTREE_H

#include "colcache.h"

struct ColCache;
enum { TREE_COLS = 6 };

typedef struct ColTree {
    const struct TreeNode *root;
    int ncols, cols[TREE_COLS]; /* the columns it reads */
} ColTree;

/* The condition w as a tree over t's columns, or NULL. */
struct EvalCtx;
const ColTree *coltree_of(struct EvalCtx *ctx, const Expr *w, const Table *t);
/* (a, b) < (x, y), a bound EX_ROWCMP, as a < x OR a = x AND b < y; NULL: a
 * side is a subquery. */
Expr *row_comparison(Arena *a, const Expr *e);
/* w as a simple term (colcache.c). */
bool colcache_term(struct EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out);

/* Of the rows lo … hi - 1 (one block of the copies cs, up to date), those
 * for which the tree is true, or not decided (CC_UNDECIDED; NULL too with
 * nulls): into out. */
size_t coltree_filter(const ColTree *x, struct ColCache *const *cs, size_t lo, size_t hi, bool nulls, uint32_t *out);
/* For each of those rows whether it is true, false or not decided (1 each; none:
 * NULL); true if all are decided. */
bool coltree_masks(const ColTree *x, struct ColCache *const *cs, size_t lo, size_t rows, uint8_t *yes, uint8_t *no, uint8_t *open);
/* For row i: 1 true, 0 false or NULL, -1 undecided (NULL too with nulls). */
int coltree_at(const ColTree *x, struct ColCache *const *cs, size_t i, bool nulls);

#endif
