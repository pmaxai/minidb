/* Shared by narrow.c (rowid lookups, what a table in a file is read for)
 * and ixpick.c (lookups in indexes): conditions of WHERE on one table that
 * compare a column with something fixed while the query runs once. */
#ifndef MINIDB_NARROW_INT_H
#define MINIDB_NARROW_INT_H

#include "colindex.h"
#include "exec_int.h"

enum { AND_TERMS = 16 };
/* The terms of the AND chain w from out[n] on (the first AND_TERMS). */
int narrow_terms(const Expr *w, const Expr **out, int n);
/* Fixed while this query runs once: constants and the enclosing queries'
 * columns, or expressions of them (a correlated subquery's key). */
bool narrow_fixed(const Expr *e);
/* Does q, a subquery of a query's, give the same for all rows of that (it ran, and reads those of queries around it at most)? */
bool narrow_sub_fixed(const struct Select *q);
/* The value of k, fixed, as a comparison with an expression of affinity aff
 * converts it. False if that converts the other side, or k fails (WHERE
 * reports it). */
bool narrow_value(EvalCtx *ctx, const Expr *k, int aff, Value *v);
/* Which values of the other side (of affinity aff) the comparison with k
 * would convert: numbers to texts, or texts to numbers (0: none; xvals.h
 * XV_…); and the value of k then, whatever happens to the others. */
int narrow_converts(const Expr *k, int aff);
bool narrow_converted(EvalCtx *ctx, const Expr *k, int aff, Value *v);
/* The values of the IN term w on an expression of affinity caff, as the
 * comparison converts them, NULLs left out; false also when a subquery
 * gives more than max of them. */
bool narrow_in_list(EvalCtx *ctx, const Expr *w, int caff, size_t max, Value **vals, int *n);
/* The values of w, x IN (SELECT …), if they are the same for all rows (0: not known). */
size_t narrow_set(EvalCtx *ctx, const Expr *w, const Value **vals);
/* … each: also of a subquery that reads the current row. */
bool narrow_in_values(EvalCtx *ctx, const Expr *w, int caff, size_t max, bool each, Value **vals, int *n);
/* Lookups beat a scan for at most this many values of a subquery. */
size_t narrow_lookups_max(const Table *t);
/* The rowids of an IN list on the rowid, sorted, each once. */
bool narrow_rowids(EvalCtx *ctx, const Expr *w, size_t max, int64_t **ids, int *n);
/* A bound that the order of an index compares as SQL does for an
 * expression of affinity aff (NULL: no bound). */
bool narrow_plain_bound(const Value *v, int aff);

/* Limits the scan of one table to the rows an index, a range or list of
 * rowids finds for WHERE; false if nothing usable does. */
bool scan_pick(Scan *sc, Table *t, const Expr *where);

#endif
