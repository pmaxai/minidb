/* UNION, INTERSECT and EXCEPT of rows in memory: each side as its different
 * rows in the order of all columns (as SQLite gives them), then merged. */
#ifndef MINIDB_SETOPS_H
#define MINIDB_SETOPS_H

#include "ast.h"
#include "value.h"

/* Lists of rows of ncols values; colls: per column how its texts compare. */
typedef struct SetOrder {
    int ncols;
    const int *colls;
} SetOrder;

/* Sorts the rows (equal ones stay in their order). */
void rows_sort(const SetOrder *o, Value **rows, size_t n);
/* … and leaves only the first of equal ones (1 = 1.0); returns how many. */
size_t rows_to_set(const SetOrder *o, Value **rows, size_t n);
/* a op b of two such sets into out (room for both); returns how many. Of
 * equal rows UNION takes b's, the others a's, as SQLite does. */
size_t rows_merge(const SetOrder *o, CompoundOp op, Value *const *a, size_t na, Value *const *b, size_t nb, Value **out);

#endif
