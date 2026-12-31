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
    int layers; /* queries on a UNION ALL's rows that are being looked through (fold_union.c) */
    const EvalCtx *outer; /* the query around the one that things are folded into (NULL: none, or that is not looked at) */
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

/* ---- fold_sub.c ---- */
/* Subqueries among what is taken: how their names of the folded query's
 * columns are found (NULL: there are none left, e is a copy to be copied). */
typedef struct SubTaking {
    Db *db;
    Arena *a;
    size_t ctes; /* WITH tables in sight */
    int *nodes;
    Expr *(*column)(void *ud, const Expr *e);
    void *ud;
    bool as_text; /* e, as it is written, is to stand in a query further in: it may read views and WITH tables, too; */
    bool stored;  /* … it is a view's text (FromItem.stored) */
} SubTaking;
/* A copy of e, a subquery, EXISTS or IN (SELECT …), but for its left side. */
Expr *fold_take_sub(const SubTaking *t, const Expr *e);
/* The tables e names, subqueries and all, get numbers that much higher. */
void fold_shift(Expr *e, int by);
/* e stands at off now, in a query `depth` levels inside. */
void fold_placed(Expr *e, uint32_t off, uint32_t end, int depth);
/* The numbered columns in e are those of a query `depth` levels out from
 * the one it is folded into. */
void fold_outwards(Expr *e, int depth);
bool fold_has_sub(Expr *e);
/* fn for each expression that s has by itself (deep: and its FROM
 * subqueries), and for those right below e; false: fn said so. */
bool fold_each(Select *s, bool deep, bool (*fn)(void *ud, Expr **e), void *ud);
bool fold_below(Expr *e, bool (*fn)(void *ud, Expr **e), void *ud);
/* Does WHERE or an ON of s name one of the columns with a subquery in it? */
bool fold_subs_named(const Select *s, Expr *where, const char *table, const char **names, Expr *const *cols, int ncols);

/* ---- fold_limit.c ---- */
/* The one thing s reads is a query with a LIMIT, but no ORDER BY, and s sorts
 * its rows (SELECT * FROM (SELECT v FROM t LIMIT 3) ORDER BY v): in SQLite,
 * which merges the two, the LIMIT counts the sorted rows then: the three
 * smallest of all. The same where a window function sorts them. n->q becomes
 * the query without its LIMIT, *limit that; false: not so. */
bool fold_limit_out(Fold *f, Select *s, Named *n, Expr **limit);
bool fold_first_out(Fold *f, const Select *s, Named *n, Expr **limit);
bool fold_window_reads(Fold *f, Select *s);
/* The names in q's FROM mean the same in s (q was found with `scope` WITH
 * tables in sight). */
bool fold_same_names(const Db *db, const Select *q, size_t scope);
/* What was found as n, now with the query sub instead, as a FROM item. */
FromItem *fold_read_as(Fold *f, const FromItem *it, const Named *n, Select *sub);

/* ---- onerow.c ---- */
/* Items of s that have one row for certain, beside a large table: subqueries
 * in the places of their columns instead. */
bool fold_one_rows(Fold *f, Select *s);

/* ---- ends.c ---- */
/* s asks a large table for several of count(*), min() and max(), which it
 * knows without a pass: s has a subquery for each and no FROM. */
void ends_turn(Db *db, Select *s, Arena *a);

/* ---- fold_union.c ---- */
/* s asks for totals of a UNION ALL alone: it reads those of its cores now. */
bool fold_totals(Fold *f, Select *s);
/* s shows rows of a UNION ALL alone: it is a UNION ALL now itself. */
bool fold_rows(Fold *f, Select *s);

#endif
