/* Shared by fold.c (subqueries, WITH tables and views folded into the query
 * that reads them) and fold_limit.c (a LIMIT that SQLite takes out of one).
 * On the syntax tree, in the statement arena. */
#ifndef MINIDB_FOLD_INT_H
#define MINIDB_FOLD_INT_H

#include "exec_int.h"

enum { NODES = 4000, HEIGHT = 300, LEVELS = 12, ITEMS = 8 };

typedef struct Fold {
    Db *db;
    Arena *a;
    int nodes; /* expressions copied so far */
} Fold;

/* What a FROM item names: a table, or a query to fold (with the names a
 * WITH table's or view's column list gives). False: neither. */
typedef struct Named {
    const Table *t;
    const Select *q;
    size_t scope; /* WITH tables in sight in q */
    const char **cols;
    int ncols;
} Named;
/* scope: the WITH tables in sight of it (Db.ctes). */
bool fold_named(Fold *f, const FromItem *it, size_t scope, Named *n);
/* e, 1 or -1 say, stands in ORDER BY or GROUP BY as a value, not as the
 * number of a column (term_number). */
void fold_no_number(Expr *e);

/* ---- fold_limit.c ---- */
/* The one thing s reads is a query with a LIMIT, but no ORDER BY, and s sorts
 * its rows (SELECT * FROM (SELECT v FROM t LIMIT 3) ORDER BY v): in SQLite,
 * which merges the two, the LIMIT counts the sorted rows then: the three
 * smallest of all. The same where a window function sorts them. n->q becomes
 * the query without its LIMIT, *limit that; false: not so. */
bool fold_limit_out(Fold *f, Select *s, Named *n, Expr **limit);
/* The names in q's FROM mean the same in s (q was found with `scope` WITH
 * tables in sight). */
bool fold_same_names(const Db *db, const Select *q, size_t scope);
/* What was found as n, now with the query sub instead, as a FROM item. */
FromItem *fold_read_as(Fold *f, const FromItem *it, const Named *n, Select *sub);

#endif
