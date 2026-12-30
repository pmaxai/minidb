/* The values of an expression over one table's columns, such as
 * json_extract(meta, '$.lang') or lower(name), kept as a column copy
 * (colcache.h; area filter_scan, method columns): a condition that is
 * tested again and again for all rows, as the filters of a search are,
 * reads them like a stored column. Made when the same expression has been
 * worked out for a table's worth of rows; rows that change are worked out
 * again when they are next read. A value that cannot be had (an error)
 * counts as undecided, so whoever filters asks the row itself.
 *
 * Ownership: the copies belong to the table's CacheSet, each with the
 * expression in an arena of its own; at most MOST_COMPUTED per table, the
 * one not used for longest goes. */
#ifndef MINIDB_COMPUTED_H
#define MINIDB_COMPUTED_H

#include "cacheset.h"
#include "eval.h"

/* Their column numbers start here. */
enum { COMPUTED = 1 << 24, MOST_COMPUTED = 8 };

struct ColCache;
typedef struct Computed Computed;

/* The condition w with such copies' columns in place of its expressions, or
 * NULL: there are none for it. rows: for how many rows w is about to be
 * tested (0: only copies that are there count). */
Expr *computed_term(EvalCtx *ctx, const Expr *w, const Table *t, size_t rows);

/* The column that stands for the values of e; NULL: there is no copy (yet), or it has more than
 * numbers and NULLs. */
Expr *computed_numbers(EvalCtx *ctx, const Expr *e, const Table *t, size_t rows);

/* The number of the column of e's values as a key of groups: numbers, NULLs
 * and texts of at most 16 bytes, which the copy tells (-1: none, or others;
 * whether it was so shows once the copy is read: computed_keys_told). */
int computed_key(EvalCtx *ctx, const Expr *e, const Table *t, size_t rows);
bool computed_keys_told(const Table *t, int col);
/* May e get such a copy some day, as a number or a key? */
bool computed_possible(EvalCtx *ctx, const Expr *e, const Table *t);

/* The affinity that column c of t brings to a comparison (-1: none). */
static inline int column_cmp_aff(const Table *t, const Expr *c) { return c->col >= COMPUTED ? c->aff : col_cmp_aff(t, c->col); }
/* c is a column of t, or stands for such a copy of it. */
static inline bool is_copy_column(const Table *t, const Expr *c) { return c->kind == EX_COLUMN && c->depth == 0 && c->col >= 0 && (c->col < t->ncols || c->col >= COMPUTED); }

/* Works out values; one per thread (NULL: the copy's own, build lock held). */
typedef struct ComputedRun ComputedRun;
ComputedRun *computed_run(const Computed *x);
void computed_run_free(ComputedRun *r);
/* The value for a row, valid until the next one; false: it cannot be had. */
bool computed_value(Computed *x, ComputedRun *r, const Row *row, Value *v);
void computed_free(Computed *x);
/* The expression, bound to the table that has the copy. */
const Expr *computed_expr(const Computed *x);
/* An expression that reads one row of another table and nothing else, by
 * lookups with the same key, strftime('%Y-%m', o.placed_at) beside the lines
 * of the orders: *by is one of the lookups, and the result the number of that
 * table's column (a copy) with the expression's value for each of its rows;
 * -1: it is no such expression, or there is no copy to be had. No build lock
 * is held. */
int computed_beside(const Computed *x, const Expr **by);
/* Some of its values are not numbers; longer: nor texts that their keys tell. */
void computed_saw(Computed *x, bool longer);

#endif
