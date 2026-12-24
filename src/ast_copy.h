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
    bool has_rowid; /* (not a view's row) */
    Value rowid;
} TrigRow;
/* The value of a column (or the rowid by one of its names), or NULL. */
const Value *trig_row_value(const TrigRow *r, const char *name);

/* nw, old: NULL if there is none (the names stay, and are unknown then).
 * Values are not copied: they must live as long as the copy. */
Stmt *ast_copy(Arena *a, const Stmt *st, const TrigRow *nw, const TrigRow *old);
Expr *ast_copy_expr(Arena *a, const Expr *e, const TrigRow *nw, const TrigRow *old);
Update *ast_copy_update(Arena *a, const Update *u);
Insert *ast_copy_insert(Arena *a, const Insert *s);

#endif
