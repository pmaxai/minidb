/* What a FROM item shows, known before anything runs: its columns' names, and
 * the stored column that one of them is, through subqueries, views and WITH
 * tables (push.c). On the syntax tree, in the statement arena. */
#ifndef MINIDB_ITEMCOLS_H
#define MINIDB_ITEMCOLS_H

#include "exec_int.h"

typedef struct ItemCols {
    const char **names;
    int n;
    bool more; /* those after them are not known */
} ItemCols;

/* What `name.column` calls it ("": nothing does). */
const char *item_called(const FromItem *it);

/* sees: how many WITH tables (Db.ctes) are in sight of what q reads, besides
 * its own. */
bool item_cols(Db *db, Arena *a, const Select *q, const FromItem *it, size_t sees, ItemCols *out);
/* … of the results of q (of a compound's first core). */
void query_cols(Db *db, Arena *a, const Select *q, size_t sees, ItemCols *out);
/* Result number pos of q, no compound: its expression, or an EX_COLUMN made
 * for one of a *; NULL: there is none, or it is not known. */
const Expr *query_col(Db *db, Arena *a, const Select *q, size_t sees, int pos);
/* The stored column that e, a column named in q, is, *t its table; NULL: it is
 * none, or not known. */
const Column *item_stored(Db *db, Arena *a, const Select *q, size_t sees, const Expr *e, const Table **t);
/* Is there a distance between vectors in e, of q, or behind a column that it
 * names (a subquery's dist)? */
bool item_names_distance(Db *db, Arena *a, const Select *q, size_t sees, const Expr *e);
/* Is one of the stored tables that q reads, at whatever depth, a large one? */
bool query_reads_large(Db *db, Arena *a, const Select *q, size_t sees);

/* The collation of e, or else of result number pos of q, a core, through
 * whatever is below it; out: the query around the one that reads q; -1: not
 * known. */
int item_collation(Db *db, Arena *a, const Select *q, size_t sees, int pos, const Expr *e, const EvalCtx *out);

/* The stored table that `it`, which sees so many WITH tables, names, or NULL. */
const Table *item_table(Db *db, const FromItem *it, size_t sees);
/* x without the CASTs and + before it, which keep a column's collation. */
const Expr *bare_column(const Expr *x);

#endif
