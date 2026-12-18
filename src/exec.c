#include "exec.h"
#include "exec_int.h"
#include "parser.h"
#include "reader.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Db *db_open(const char *path, char *errbuf, size_t errlen) {
    (void)errbuf;
    (void)errlen;
    Db *db = xcalloc(1, sizeof(Db));
    db->path = path ? xstrndup(path, strlen(path)) : NULL;
    catalog_init(&db->catalog);
    hm_init(&db->vindexes, true);
    arena_init(&db->stmt_arena, 64 * 1024);
    return db;
}

void db_close(Db *db) {
    if (!db) return;
    vindex_free_all(db);
    catalog_free(&db->catalog);
    arena_free(&db->stmt_arena);
    free(db->path);
    free(db);
}

static bool exec_create_table(Db *db, CreateTable *c, Output *out, DbError *err) {
    if (catalog_find(&db->catalog, c->name)) {
        if (c->if_not_exists) {
            out_changes(out, 0);
            return true;
        }
        return db_error(err, "table_exists", c->name_off, "table %s already exists", c->name);
    }
    for (int i = 0; i < c->ncols; i++) {
        for (int j = 0; j < i; j++) {
            const char *x = c->cols[i].name, *y = c->cols[j].name;
            if (ascii_casecmp_n(x, strlen(x), y, strlen(y)) == 0) {
                return db_error(err, "syntax_error", c->name_off, "duplicate column name: %s", x);
            }
        }
    }
    Table *t = catalog_create(&db->catalog, c->name);
    for (int i = 0; i < c->ncols; i++) table_add_column(t, c->cols[i].name, c->cols[i].type);
    out_changes(out, 0);
    return true;
}

static bool exec_drop_table(Db *db, DropTable *d, Output *out, DbError *err) {
    if (!catalog_find(&db->catalog, d->name)) {
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        return db_error(err, "no_such_table", d->name_off, "no such table: %s", d->name);
    }
    drop_table_indexes(db, d->name);
    catalog_drop(&db->catalog, d->name);
    out_changes(out, 0);
    return true;
}

/* Converts a value for storing in column c: affinity, and JSON text to
 * vectors (with a dimension check) for VECTOR(n) columns. */
static bool convert_for_column(Arena *a, const Column *c, Value v, Value *out, DbError *err,
                               uint32_t off) {
    if (c->vec_dims > 0 && v.type == VT_TEXT) {
        if (!vector_from_json(a, v.u.s, v.n, &v, err, off)) return false;
    }
    if (c->vec_dims > 0 && v.type == VT_VECTOR && (int)v.n != c->vec_dims) {
        db_error(err, "vector_dimension_mismatch", off, "column %s expects %d dimensions, got %u",
                 c->name, c->vec_dims, v.n);
        db_error_hint(err, "expected %d dimensions, got %u", c->vec_dims, v.n);
        return false;
    }
    *out = apply_affinity(a, v, c->aff);
    return true;
}

static bool exec_insert(Db *db, Stmt *st, Output *out, DbError *err) {
    Insert *ins = st->insert;
    Arena *a = &db->stmt_arena;
    Table *t = catalog_find(&db->catalog, ins->table);
    if (!t) return db_error(err, "no_such_table", ins->table_off, "no such table: %s", ins->table);
    int ntarget = ins->cols ? ins->ncols : t->ncols;
    int *target = arena_alloc(a, sizeof(int) * (size_t)(ntarget + 1));
    for (int i = 0; i < ntarget; i++) {
        if (!ins->cols) {
            target[i] = i;
            continue;
        }
        target[i] = table_find_column(t, ins->cols[i]);
        if (target[i] < 0) {
            db_error(err, "no_such_column", ins->col_offs[i], "table %s has no column named %s",
                     t->name, ins->cols[i]);
            column_list_hint(err, t);
            return false;
        }
    }
    if (ins->row_len != ntarget) {
        if (ins->cols) {
            return db_error(err, "syntax_error", st->off, "%d values for %d columns", ins->row_len,
                            ntarget);
        }
        return db_error(err, "syntax_error", st->off, "table %s has %d columns but %d values were supplied",
                        t->name, t->ncols, ins->row_len);
    }
    /* Evaluate every row first, so a failing row stores nothing. */
    EvalCtx ctx = {.arena = a, .err = err};
    Value **rows = arena_alloc(a, sizeof(Value *) * (size_t)(ins->nrows + 1));
    for (int r = 0; r < ins->nrows; r++) {
        Value *vals = arena_alloc(a, sizeof(Value) * (size_t)(t->ncols + 1));
        for (int i = 0; i < ntarget; i++) {
            Expr *e = ins->rows[r][i];
            Value v;
            if (!bind_expr(e, NULL, err) || !eval_expr(&ctx, e, &v)) return false;
            if (!convert_for_column(a, &t->cols[target[i]], v, &vals[target[i]], err, e->off)) {
                return false;
            }
        }
        rows[r] = vals;
    }
    for (int r = 0; r < ins->nrows; r++) table_insert(t, rows[r]);
    out_changes(out, ins->nrows);
    return true;
}

void db_execute(Db *db, const char *text, size_t len, int line, int col, Output *out) {
    DbError err = {0};
    Stmt *st = parse_statement(&db->stmt_arena, text, len, &err);
    bool ok = false;
    if (st) {
        switch (st->kind) {
        case ST_SELECT: ok = exec_select(db, st->select, out, &err); break;
        case ST_CREATE_TABLE: ok = exec_create_table(db, st->create, out, &err); break;
        case ST_DROP_TABLE: ok = exec_drop_table(db, st->drop, out, &err); break;
        case ST_INSERT: ok = exec_insert(db, st, out, &err); break;
        case ST_CREATE_VECTOR_INDEX: ok = exec_create_vector_index(db, st->vindex, out, &err); break;
        case ST_DROP_INDEX: ok = exec_drop_index(db, st->drop_index, out, &err); break;
        }
        if (!ok && !err.set) db_error(&err, "internal_error", st->off, "statement failed");
    }
    if (err.set) {
        out_discard(out);
        int l, c;
        size_t off = err.off <= len ? err.off : len;
        text_position(text, off, line, col, &l, &c);
        out_error(out, &err, l, c);
    }
    arena_reset(&db->stmt_arena);
}
