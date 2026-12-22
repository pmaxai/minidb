/* Statements kept parsed for many runs with different parameter values
 * (--requests: prepared statements, and texts with parameters sent again).
 *
 * The executor writes into the syntax tree while it runs (binding,
 * per-statement caches), so a Prep keeps an image of the tree as parsed
 * and puts it back, at the same addresses, before each run.
 *
 * Ownership: prep_new's caller frees it; the text must outlive it. */
#ifndef MINIDB_PREP_H
#define MINIDB_PREP_H

#include "ast.h"

typedef struct Prep Prep;

/* NULL: the text is no statement, or one that is better parsed again. */
Prep *prep_new(const char *sql, size_t len);
/* The statement as freshly parsed with these values (valid until the
 * next call); NULL: parse the text (which then explains what is wrong
 * with the values). */
Stmt *prep_bind(Prep *p, const Params *params);
/* INSERT … VALUES (one row) run once per set of values, as one INSERT of
 * n rows (built in a), so that their texts are embedded together and one
 * statement does the work of n; NULL: not such a statement. The caller
 * runs the sets one by one if it fails (for the error as it is then). */
Stmt *prep_bind_rows(Prep *p, const Params *sets, int n, Arena *a);
void prep_free(Prep *p);

/* A copy of an expression as parsed (not bound yet), of the kinds usual in
 * VALUES and SET; false for others (a subquery's tree is not copied). */
bool copy_expr(Arena *a, const Expr *e, Expr **out);

#endif
