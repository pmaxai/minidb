/* What CREATE TABLE, CREATE INDEX and ADD COLUMN refuse before anything is
 * made, as SQLite does: see exec_int.h. */
#include <string.h>

#include "dml.h"
#include "exec_int.h"
#include "func_more.h"
#include "functions.h"
#include "parser.h"
#include "store.h"

bool name_allowed(const char *name, uint32_t off, DbError *err) {
    if (ascii_casecmp_n(name, strlen(name) < 7 ? strlen(name) : 7, "sqlite_", 7) != 0) return true;
    db_error(err, "syntax_error", off, "object name reserved for internal use: %s", name);
    db_error_hint(err, "names may not start with sqlite_; choose another one");
    return false;
}

static bool one_of(const char *name, const char *const *list, int n) {
    for (int i = 0; i < n; i++) {
        if (ascii_casecmp_n(name, strlen(name), list[i], strlen(list[i])) == 0) return true;
    }
    return false;
}

bool no_table(Db *db, char schema, const char *name, uint32_t off, const char *what, DbError *err) {
    static const char *const main[] = {"sqlite_schema", "sqlite_master"}, *const temp[] = {"sqlite_temp_schema", "sqlite_temp_master"};
    static const char *const own[] = {"minidb_schema", "minidb_methods", "minidb_models", "minidb_branches", "minidb_sessions", "sqlite_sequence"};
    const bool of_main = one_of(name, main, 2), of_temp = one_of(name, temp, 2) && schema != 'm';
    if (of_main || of_temp) {
        db_error(err, "syntax_error", off, "table %s may not be %s", of_temp || schema == 't' ? "sqlite_temp_master" : "sqlite_master", what);
        db_error_hint(err, "it lists what is there: CREATE, ALTER TABLE and DROP change it");
    } else if (one_of(name, own, 6)) {
        db_error(err, "syntax_error", off, "table %s may not be %s", name, what);
        db_error_hint(err, "it is made when it is read, from what minidb knows");
    } else {
        return table_not_there(db, schema, name, off, err);
    }
    return false;
}

bool table_not_there(Db *db, char schema, const char *name, uint32_t off, DbError *err) {
    db_error(err, "no_such_table", off, "no such table: %s%s", schema == 's' ? "main." : schema_prefix(schema), name);
    const Table *t = catalog_find(&db->catalog, name);
    if (!t) table_list_hint(db, err, name);
    else if (t->temp && schema != 's') db_error_hint(err, "%s is a TEMP %s: expected temp.%s, or the name alone", name, t->view_sql ? "view" : "table", name);
    else if (t->temp) db_error_hint(err, "%s is a TEMP %s, which stored views and triggers do not see: expected temp.%s, or CREATE TEMP VIEW, CREATE TEMP TRIGGER", name,
                                     t->view_sql ? "view" : "table", name);
    else db_error_hint(err, "%s is a stored %s: expected main.%s, or the name alone", name, t->view_sql ? "view" : "table", name);
    return false;
}

bool expr_restricted_ok(const Expr *e, const char *what, int refuse, DbError *err) {
    if (!e) return true;
    if (e->sub && !(refuse & SUBS_ARE_FINE)) return db_error(err, "syntax_error", e->off, "subqueries prohibited in %s", what);
    if (e->kind == EX_FUNC && (e->win || aggregate_kind(e) != AGG_NONE)) {
        return db_error(err, "misuse_of_aggregate", e->off, "misuse of %s function %s()", e->win ? "window" : "aggregate", e->name);
    }
    if (e->kind == EX_FUNC && (((refuse & NO_NONDET) && e->fdef && e->fdef->nondet) || ((refuse & NO_CLOCK) && e->clock))) {
        return db_error(err, "syntax_error", e->off, "non-deterministic functions prohibited in %s", what);
    }
    if ((refuse & NO_QUALIFIER) && e->kind == EX_COLUMN && e->table) {
        db_error(err, "syntax_error", e->off, "the \".\" operator prohibited in %s", what);
        db_error_hint(err, "write the column alone: %s", e->name);
        return false;
    }
    if ((refuse & NO_ROWID) && e->kind == EX_COLUMN && e->col < 0) return db_error(err, "no_such_column", e->off, "no such column: %s", e->name);
    if (e->kind == EX_MATCH || e->kind == EX_FTS_AUX || ((refuse & NO_ROWS) && (e->kind == EX_ROW || e->kind == EX_ROWCMP))) {
        return db_error(err, "syntax_error", e->off, "this expression is not supported in %s", what);
    }
    if (!expr_restricted_ok(e->a, what, refuse, err) || !expr_restricted_ok(e->b, what, refuse, err) ||
        !expr_restricted_ok(e->c, what, refuse, err)) {
        return false;
    }
    for (int i = 0; i < e->nargs; i++) {
        if (!expr_restricted_ok(e->args[i], what, refuse, err)) return false;
    }
    return true;
}

void expr_pure(Expr *e, enum PureUse use) {
    if (!e) return;
    if (e->kind == EX_FUNC && !e->clock) e->pure = (unsigned char)use;
    expr_pure(e->a, use);
    expr_pure(e->b, use);
    expr_pure(e->c, use);
    for (int i = 0; i < e->nargs; i++) expr_pure(e->args[i], use);
}

static bool is_word(const Expr *e, const char *w) {
    return e->kind == EX_LITERAL && e->lit.type == VT_TEXT && e->lit.n == strlen(w) && ascii_casecmp_n(e->lit.u.s, e->lit.n, w, strlen(w)) == 0;
}

bool expr_clock_ok(const Expr *e, DbError *err) {
    if (!e) return true;
    if (e->kind == EX_FUNC && e->pure && e->fdef >= date_functions && e->fdef < date_functions + n_date_functions) {
        const int first = strcmp(e->fdef->name, "strftime") == 0; /* (its format) */
        bool reads = e->nargs <= first;
        for (int i = first; i < e->nargs; i++) reads |= is_word(e->args[i], "now") || is_word(e->args[i], "localtime") || is_word(e->args[i], "utc");
        if (reads) return clock_error(e, err);
    }
    if (!expr_clock_ok(e->a, err) || !expr_clock_ok(e->b, err) || !expr_clock_ok(e->c, err)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!expr_clock_ok(e->args[i], err)) return false;
    }
    return true;
}

/* A CHECK's or generated column's text, whose errors are `at` further on
 * in the statement; NULL if something is wrong with it. */
static Expr *bound_text(Db *db, const SourceList *sl, const char *text, uint32_t at, const char *what, int refuse, DbError *err) {
    Expr *e = parse_expression(&db->stmt_arena, text, strlen(text), err);
    if (e && bind_expr(e, sl, err) && agg_check_where(NULL, e, err) && expr_restricted_ok(e, what, refuse, err)) return e;
    err->off += at;
    return NULL;
}

/* Whether e reads no row (functions are fine, unknown ones are an error
 * when the DEFAULT is used). */
static bool reads_nothing(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_COLUMN || e->sub) return false;
    if (!reads_nothing(e->a) || !reads_nothing(e->b) || !reads_nothing(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!reads_nothing(e->args[i])) return false;
    }
    return true;
}

static Expr *default_text(const ColumnDef *cd, Arena *a, DbError *err) {
    Expr *e = parse_expression(a, cd->default_sql, strlen(cd->default_sql), err);
    if (e && reads_nothing(e)) return e;
    if (e) db_error(err, "syntax_error", cd->off, "default value of column [%s] is not constant", cd->name);
    else err->off = cd->off;
    return NULL;
}

static void mark_read(const Expr *e, bool *read, int n) {
    if (!e) return;
    if (e->kind == EX_COLUMN && e->depth == 0 && e->col >= 0 && e->col < n) read[e->col] = true;
    mark_read(e->a, read, n);
    mark_read(e->b, read, n);
    mark_read(e->c, read, n);
    for (int i = 0; i < e->nargs; i++) mark_read(e->args[i], read, n);
}

int gen_order(const Table *t, Expr *const *gens, int *order, int *loop, Arena *a) {
    const int nc = t->ncols;
    int n = 0, want = 0;
    *loop = -1;
    for (int c = 0; c < nc; c++) want += gens[c] != NULL;
    if (!want) return 0;
    bool *done = arena_alloc(a, (size_t)nc + 1), *read = arena_alloc(a, (size_t)nc + 1);
    while (n < want) {
        const int before = n;
        for (int c = 0; c < nc; c++) {
            if (!gens[c] || done[c]) continue;
            memset(read, 0, (size_t)nc);
            mark_read(gens[c], read, nc);
            bool ready = true;
            for (int k = 0; k < nc && ready; k++) ready = !read[k] || !gens[k] || done[k];
            if (!ready) continue;
            order[n++] = c;
            done[c] = true;
        }
        if (n > before) continue;
        for (int c = 0; c < nc; c++) { /* a circle: these wait for each other */
            if (!gens[c] || done[c]) continue;
            *loop = c;
            order[n++] = c;
            done[c] = true;
        }
    }
    return n;
}

bool create_exprs_ok(Db *db, Table *t, const CreateTable *c, DbError *err) {
    Arena *a = &db->stmt_arena;
    SourceList sl;
    Source src;
    if (!single_source(db, t->name, 0, c->name_off, &sl, &src, err)) return false;
    for (int i = 0; i < c->nchecks; i++) {
        if (!bound_text(db, &sl, c->checks[i], c->check_offs[i], "CHECK constraints", 0, err)) return false;
    }
    Expr **gens = arena_alloc(a, sizeof(Expr *) * (size_t)(c->ncols + 1));
    for (int i = 0; i < c->ncols; i++) {
        const ColumnDef *cd = &c->cols[i];
        if (cd->default_sql && !default_text(cd, a, err)) return false;
        if (cd->gen_sql && !(gens[i] = bound_text(db, &sl, cd->gen_sql, cd->gen_expr_off, "generated columns", NO_NONDET | NO_ROWID | NO_CLOCK | NO_QUALIFIER, err))) return false;
    }
    int loop, *order = arena_alloc(a, sizeof(int) * (size_t)(t->ncols + 1));
    gen_order(t, gens, order, &loop, a);
    if (loop >= 0) return db_error(err, "syntax_error", c->cols[loop].gen_off, "generated column loop on \"%s\"", c->cols[loop].name);
    for (int k = 0; k < c->nkeys; k++) {
        for (int j = 0; j < c->keys[k].n && c->keys[k].primary; j++) {
            const int col = table_find_column(t, c->keys[k].cols[j]);
            if (col >= 0 && gens[col]) {
                return db_error(err, "syntax_error", c->keys[k].offs[j], "generated columns cannot be part of the PRIMARY KEY");
            }
        }
    }
    return true;
}

bool added_exprs_ok(Db *db, const SourceList *sl, const CreateTable *c, DbError *err) {
    const ColumnDef *cd = &c->cols[0];
    for (int i = 0; i < c->nchecks; i++) {
        if (!bound_text(db, sl, c->checks[i], c->check_offs[i], "CHECK constraints", 0, err)) return false;
    }
    return !cd->gen_sql || bound_text(db, sl, cd->gen_sql, cd->gen_expr_off, "generated columns", NO_NONDET | NO_ROWID | NO_CLOCK | NO_QUALIFIER, err);
}

/* What SQLite finds out without running it (sqlite3ValueFromExpr): the
 * value rows that are there already get. */
static bool plain_value(const Expr *e) {
    while (e->kind == EX_CAST || (e->kind == EX_UNARY && (e->op == OP_NEG || e->op == OP_POS))) e = e->a;
    return e->kind == EX_LITERAL;
}

bool added_default(bool filled, const ColumnDef *cd, Arena *a, Value *out, DbError *err) {
    *out = v_null();
    if (!cd->default_sql) return true;
    Expr *e = default_text(cd, a, err);
    if (!e) return false;
    if (!filled) return true;
    if (!plain_value(e)) {
        db_error(err, "syntax_error", cd->off, "cannot add a column with non-constant default");
        db_error_hint(err, "the rows the table has need one value; add the column without DEFAULT and UPDATE it");
        return false;
    }
    EvalCtx ctx = {.arena = a, .err = err};
    return bind_expr(e, NULL, err) && eval_expr(&ctx, e, out);
}
