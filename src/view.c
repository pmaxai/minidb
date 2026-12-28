/* Views (SPEC stage 13): CREATE VIEW / DROP VIEW and reading a view in
 * FROM. A view is a Table in the catalog with view_sql set (its CREATE
 * VIEW text) and no rows, so branches, transactions and the file carry
 * it like a table (store.c writes the text, see dec_views); in FROM its
 * query runs into a temporary table (columns renamed to the names given
 * in CREATE VIEW v(a, b)). */
#include "exec_int.h"
#include "parser.h"
#include "store.h"
#include "temp.h"
#include "trigger.h"
#include "unread.h"

#include <stdlib.h>
#include <string.h>

#define VIEW_DEPTH_MAX 64

static _Thread_local int view_depth; /* views opened inside views (a circular definition stops here) */

bool view_write_error(Db *db, const Table *t, uint32_t off, DbError *err) {
    TrigRow none;
    if (!trig_no_row(db, t, &none, err)) return false; /* (SQLite looks at what it reads first) */
    db_error(err, "syntax_error", off, "cannot modify %s because it is a view", t->name);
    db_error_hint(err, "a view is a stored query: change the tables it reads instead");
    return false;
}

bool exec_create_view(Db *db, Stmt *st, const char *text, size_t len, Output *out, DbError *err) {
    ViewDef *v = st->view;
    if (!name_allowed(v->name, v->name_off, err)) return false;
    Table *old = catalog_find(&db->catalog, v->name);
    if (old) {
        if (v->if_not_exists) {
            out_changes(out, 0);
            return true;
        }
        db_error(err, "table_exists", v->name_off, "%s %s already exists", old->view_sql ? "view" : "table", v->name);
        db_error_hint(err, "choose another name, or DROP %s %s first", old->view_sql ? "VIEW" : "TABLE", v->name);
        return false;
    }
    if (index_name_used(db, v->name)) {
        db_error(err, "index_exists", v->name_off, "there is already an index named %s", v->name);
        return false;
    }
    size_t s = v->name_off, e = len;
    while (e > s && (text[e - 1] == ';' || text[e - 1] == ' ' || text[e - 1] == '\n' || text[e - 1] == '\t' ||
                     text[e - 1] == '\r')) {
        e--;
    }
    Table *t = catalog_create(&db->catalog, v->name);
    t->temp = v->temp;
    txn_mark_new(db, t);
    StrBuf sql; /* (from the name on, as SQLite keeps it) */
    sb_init(&sql);
    sb_puts(&sql, "CREATE VIEW ");
    sb_append(&sql, text + s, e - s);
    t->view_sql = sb_take(&sql);
    for (int i = 0; i < v->ncols; i++) table_add_column(t, v->cols[i], "");
    out_changes(out, 0);
    return true;
}

bool exec_drop_view(Db *db, Stmt *st, Output *out, DbError *err) {
    ViewDef *v = st->view;
    Table *t = catalog_find(&db->catalog, v->name);
    if (!t || !t->view_sql || schema_mismatch(t, v->schema)) {
        if (t && schema_mismatch(t, v->schema)) t = NULL;
        if (!t && v->if_exists) {
            out_changes(out, 0);
            return true;
        }
        if (t) {
            db_error(err, "syntax_error", v->name_off, "use DROP TABLE to delete table %s", v->name);
            db_error_hint(err, "%s is a table, not a view", v->name);
            return false;
        }
        db_error(err, "no_such_table", v->name_off, "no such view: %s%s", schema_prefix(v->schema), v->name);
        table_list_hint(db, err, v->name);
        return false;
    }
    temp_triggers_drop(db, v->name);
    txn_drop_table(db, t);
    out_changes(out, 0);
    return true;
}

typedef struct ViewSink {
    Db *db;
    Table *t;
} ViewSink;

Table *view_open(Db *db, const Table *view, const FromItem *it, EvalCtx *ctx) {
    DbError *err = ctx->err;
    const uint32_t off = it->off;
    if (view_depth >= VIEW_DEPTH_MAX) {
        db_error(err, "too_complex", off, "view %s is circularly defined or nested too deeply", view->name);
        db_error_hint(err, "views may read other views at most %d levels deep", VIEW_DEPTH_MAX);
        return NULL;
    }
    DbError perr = {0};
    Stmt *st = parse_kept(&db->stmt_arena, view->view_sql, view->temp, &perr);
    if (!st || st->kind != ST_CREATE_VIEW) {
        db_error(err, "internal_error", off, "the definition of view %s cannot be read", view->name);
        return NULL;
    }
    const char **names = arena_alloc(&db->stmt_arena, sizeof(char *) * (size_t)(view->ncols + 1));
    for (int i = 0; i < view->ncols; i++) names[i] = view->cols[i].name;
    push_into(ctx, it, st->view->select, names, view->ncols, 0);
    unread_note(ctx, it, st->view->select, names, view->ncols, 0);
    Table *t = NULL;
    NameProbe *probe = name_probe; /* (another text) */
    name_probe = NULL;
    view_depth++;
    bool ok = view_run(db, st->view->select, &t, err);
    view_depth--;
    name_probe = probe;
    if (!ok) return NULL;
    if (st->view->select->no_memo) outer_unsteady(ctx);
    free(t->name); /* (v.column) */
    t->name = xstrndup(view->name, strlen(view->name));
    if (view->ncols) {
        if (t->ncols != view->ncols) {
            db_error(err, "syntax_error", off, "expected %d columns for '%s' but got %d", view->ncols, view->name,
                     t->ncols);
            db_error_hint(err, "the view's column list and its query must have the same number of columns");
            return NULL; /* (t is a statement temp table) */
        }
        for (int i = 0; i < t->ncols; i++) {
            free(t->cols[i].name);
            t->cols[i].name = xstrndup(view->cols[i].name, strlen(view->cols[i].name));
        }
    }
    return t;
}
