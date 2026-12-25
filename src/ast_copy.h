/* Copies of statements as parsed (not bound, not run yet), with a row's
 * values in place of NEW.column / OLD.column: triggers (trigger.h). */
#ifndef MINIDB_AST_COPY_H
#define MINIDB_AST_COPY_H

#include "arena.h"
#include "ast.h"

/* What NEW or OLD stands for. */
typedef struct TrigRow {
    int n;
    const char *const *names;
    const Value *vals;
    const int *colls; /* the columns' collations */
    bool has_rowid; /* (not a view's row) */
    Value rowid;
    int ipk; /* the column that is the rowid; -1: none */
} TrigRow;

/* nw, old: NULL if there is none (the names stay, and are unknown then).
 * Values are not copied: they must live as long as the copy. */
Stmt *ast_copy(Arena *a, const Stmt *st, const TrigRow *nw, const TrigRow *old);
Expr *ast_copy_expr(Arena *a, const Expr *e, const TrigRow *nw, const TrigRow *old);
Update *ast_copy_update(Arena *a, const Update *u);
Insert *ast_copy_insert(Arena *a, const Insert *s);
/* The WITH tables w[0 … n), in a row. */
Cte *ast_copy_with(Arena *a, Cte *const *w, int n);

#endif
