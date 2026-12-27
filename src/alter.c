/* ALTER TABLE … ADD COLUMN and … RENAME TO. */
#include "colindex.h"
#include "def_text.h"
#include "xindex.h"
#include "fts.h"
#include "exec_int.h"
#include "rowmem.h"
#include "rows.h"
#include "store.h"
#include "fkey.h"
#include "trigger.h"
#include "parser.h"

#include <stdlib.h>
#include <string.h>

/* Undoes the schema part of a failed ADD COLUMN. */
static void undo_add(Table *t, int nchecks_before) {
    Column *c = &t->cols[--t->ncols];
    free(c->name);
    free(c->decl_type);
    free(c->default_sql);
    free(c->fill);
    free(c->gen_sql);
    free(c->gen_model);
    free(c->gen_fp);
    while (t->nchecks > nchecks_before) free(t->checks[--t->nchecks].sql);
}

void alter_rows(Db *db, Table *t, int from, const Value *added) {
    enum { AHEAD = 8 };
    Value *vals = arena_alloc(&db->stmt_arena, sizeof *vals * (size_t)(t->ncols + 1));
    const size_t before = sizeof *vals * (size_t)from, after = added ? 0 : sizeof *vals * (size_t)(t->ncols - from);
    if (added) vals[from] = *added;
    RowBulk bulk = {0};
    rows_writable(t);
    for (size_t r = 0; r < t->rows.len; r++) {
        if (r + AHEAD < t->rows.len) __builtin_prefetch(t->rows.items[r + AHEAD]->vals);
        Row *row = t->rows.items[r];
        memcpy(vals, row->vals, before);
        if (after) memcpy(vals + from, row->vals + from + 1, after);
        Row *fresh = row_new_bulk(&bulk, t, vals, row->rowid); /* copies out of the old row first */
        rows_gone(t, row);
        rows_put(t, fresh);
        t->rows.items[r] = fresh;
    }
    row_bulk_end(&bulk);
}

static bool add_column(Db *db, Table *t, const AlterTable *al, const char *text, Output *out, DbError *err) {
    const CreateTable *c = al->add;
    Arena *a = &db->stmt_arena;
    const ColumnDef *cd = &c->cols[0];
    if (table_find_column(t, cd->name) >= 0) {
        return db_error(err, "syntax_error", cd->off, "duplicate column name: %s", cd->name);
    }
    if (c->nkeys) {
        return db_error(err, "syntax_error", cd->off, "cannot add a PRIMARY KEY or UNIQUE column");
    }
    Value dflt;
    const bool filled = store_count(db, t) > 0;
    if (!added_default(filled, cd, a, &dflt, err)) return false;
    if (cd->gen_sql && cd->gen_stored && filled) {
        return db_error(err, "syntax_error", cd->gen_off, "cannot add a STORED column");
    }
    if (cd->not_null && dflt.type == VT_NULL && filled && !cd->gen_sql) {
        return db_error(err, "not_null_violation", cd->off, "cannot add a NOT NULL column with default value NULL");
    }
    if (c->nfks && fk_on(db) && filled && dflt.type != VT_NULL) {
        return db_error(err, "syntax_error", cd->off, "Cannot add a REFERENCES column with non-NULL default value");
    }
    /* schema first, so the constraint checks see the new column */
    int nchecks_before = t->nchecks;
    table_add_column(t, cd->name, cd->type);
    Column *col = &t->cols[t->ncols - 1];
    col->not_null = cd->not_null;
    col->nn_conflict = cd->nn_conflict;
    t->conflicts |= cd->nn_conflict != OC_NONE;
    col->coll = cd->coll;
    if (t->strict) { /* the new column's type must be one STRICT knows */
        DbError e2 = {0};
        if (!table_set_strict(t, &e2)) {
            undo_add(t, t->nchecks);
            db_error(err, "syntax_error", cd->off, "error in table %s after add column: %s", t->name, e2.message);
            return false;
        }
    }
    if (cd->default_sql) col->default_sql = xstrndup(cd->default_sql, strlen(cd->default_sql));
    if (cd->gen_sql) {
        col->gen_sql = xstrndup(cd->gen_sql, strlen(cd->gen_sql));
        col->gen_stored = cd->gen_stored;
        if (!column_track_model(col, cd->gen_off, err)) {
            undo_add(t, t->nchecks);
            return false;
        }
    }
    if (c->nchecks) {
        t->checks = xrealloc(t->checks, sizeof *t->checks * (size_t)(t->nchecks + c->nchecks));
        for (int i = 0; i < c->nchecks; i++) {
            t->checks[t->nchecks++] = (TableCheck){xstrndup(c->checks[i], strlen(c->checks[i])), t->ncols - 1};
        }
    }
    Value v = apply_affinity(a, dflt, col->aff);
    DbError no = {0};
    bool fits = !filled || cd->gen_sql || convert_for_column(a, t, t->ncols - 1, dflt, &v, &no, 0);
    const bool same = fits && !cd->gen_sql && !c->nchecks; /* (one value for all rows, and nothing to test) */
    size_t n = same ? 0 : t->rows.len;
    Value **vals = arena_alloc(a, sizeof(Value *) * (n + 1));
    int64_t *rowids = arena_alloc(a, sizeof(int64_t) * (n + 1));
    for (size_t r = 0; r < n; r++) {
        const Row *row = t->rows.items[r];
        vals[r] = arena_alloc_raw(a, sizeof(Value) * (size_t)t->ncols);
        memcpy(vals[r], row->vals, sizeof(Value) * (size_t)(t->ncols - 1));
        vals[r][t->ncols - 1] = v;
        rowids[r] = row->rowid;
    }
    bool *gone = arena_alloc_raw(a, n + 1); /* every row is rewritten */
    memset(gone, 1, n + 1);
    SourceList sl = {0};
    Source src = {.t = t, .name = t->name};
    sl.src = &src;
    sl.n = 1;
    sl.width = t->ncols + 1;
    Cons cs;
    bool ok = added_exprs_ok(db, &sl, c, err) && cons_prepare(db, t, &sl, &cs, err);
    for (size_t r = 0; ok && cd->gen_sql && r < n; r++) {
        Value g;
        ok = cons_generated(&cs, t->ncols - 1, vals[r], rowids[r], &g);
        if (ok) fits = convert_for_column(a, t, t->ncols - 1, g, &vals[r][t->ncols - 1], &no, 0) && fits;
    }
    if (ok && !fits && col->strict) { /* (as SQLite, which has no more to say) */
        ok = db_error(err, "check_violation", cd->off, "type mismatch on DEFAULT");
        db_error_hint(err, "%s is a STRICT table: %s", t->name, no.message);
    }
    if (!ok ||
        !cons_check(&cs, vals, rowids, n, gone, NULL, OC_ABORT, false, false, c->name_off, err)) {
        undo_add(t, nchecks_before);
        return false;
    }
    if (!fk_define(t, c, err)) {
        undo_add(t, nchecks_before);
        return false;
    }
    const uint64_t v_start = t->version;
    if (same) alter_rows(db, t, t->ncols - 1, &v);
    else rows_writable(t);
    for (size_t r = 0; r < n; r++) {
        Row *fresh = row_new(t, vals[r], rowids[r]); /* copies out of the old row first */
        rows_gone(t, t->rows.items[r]);
        rows_put(t, fresh);
        t->rows.items[r] = fresh;
    }
    if (cd->gen_sql || (v.type != VT_NULL && (!t->root || v.type == VT_VECTOR))) table_log_all(t);
    else if (filled) t->cols[t->ncols - 1].fill = column_fill(v); /* (the rows in the file stay as they are) */
    table_touch(t);
    if (!t->xvals) colidx_carry(t, v_start); /* (the rows stay where they are) */
    table_text_added(db, t, text + al->from, al->to - al->from);
    out_changes(out, 0);
    return true;
}

static bool rename_table(Db *db, Table *t, const AlterTable *al, Output *out, DbError *err) {
    if (!name_allowed(al->new_name, al->new_name_off, err)) return false;
    if (catalog_find(&db->catalog, al->new_name) || index_name_used(db, al->new_name)) {
        return db_error(err, "table_exists", al->new_name_off,
                        "there is already another table or index with this name: %s", al->new_name);
    }
    const NewName to = {al->new_name, true};
    if (!triggers_rename(db, t, -1, &to, err) || !views_rename(db, t, -1, &to, err)) return false;
    alter_texts(t, t->name, true, &to);
    fk_rename(db, t, NULL, al->new_name);
    hm_remove(&db->catalog.tables, t->name, strlen(t->name), NULL);
    vindex_rename_table(db, t->name, al->new_name);
    char *old = t->name;
    t->name = xstrndup(al->new_name, strlen(al->new_name));
    if (t->fts) fts_table_rename(t->fts, t->name);
    hm_put(&db->catalog.tables, t->name, strlen(t->name), t);
    table_texts_renamed(db, t, old, true, &to);
    free(old);
    out_changes(out, 0);
    return true;
}

/* The table if al changes nothing but its definition and its rows were not
 * read yet: they need not be. */
static Table *def_only(Db *db, const AlterTable *al) {
    Table *t = catalog_find(&db->catalog, al->table);
    if (!t || !table_def_only(db, t) || schema_mismatch(t, al->schema) || al->cons || al->drop_column) return NULL;
    const CreateTable *c = al->add;
    if (al->rename) return t;
    if (!c || c->nkeys || c->nchecks || c->cols[0].gen_sql) return NULL;
    if (!c->cols[0].default_sql) return c->cols[0].not_null ? NULL : t;
    const char *type = c->cols[0].type ? c->cols[0].type : "";
    return t->strict || (strlen(type) >= 6 && ascii_casecmp_n(type, 6, "VECTOR", 6) == 0) ? NULL : t;
}

static bool alter_table(Db *db, AlterTable *al, const char *text, Output *out, DbError *err) {
    Table *t = def_only(db, al);
    const bool def = t != NULL;
    if (!t) t = db_table_in(db, al->table, al->schema);
    if (!t) return no_table(db, al->schema, al->table, al->table_off, "altered", err);
    if (t->view_sql && al->cons) {
        db_error(err, "syntax_error", al->table_off, "cannot edit constraints of view \"%s\"", al->table);
        db_error_hint(err, "constraints belong to the tables that %s reads", al->table);
        return false;
    }
    if (t->view_sql) {
        db_error(err, "syntax_error", al->table_off, "cannot alter %s: it is a view", al->table);
        db_error_hint(err, "DROP VIEW %s and CREATE VIEW it again", al->table);
        return false;
    }
    if (t->fts && !(al->rename && !al->column)) return fts_refuse(t, "altered", al->table_off, err);
    t = def ? table_for_def(db, t) : table_for_write(db, t);
    if (al->cons) return alter_constraint(db, t, al, text, out, err);
    if (al->rename && al->column) return alter_rename_column(db, t, al, out, err);
    if (al->rename) return rename_table(db, t, al, out, err);
    if (al->drop_column) return alter_drop_column(db, t, al, out, err);
    return add_column(db, t, al, text, out, err);
}

bool exec_alter_table(Db *db, AlterTable *al, const char *text, Output *out, DbError *err) {
    if (!al->rename || !(views_exist(db) || triggers_exist(db))) return alter_table(db, al, text, out, err);
    txn_stmt_begin(db); /* (a view may stop working through another one, a trigger on it, too) */
    const bool ok = alter_table(db, al, text, out, err) && views_bind(db, " after rename", err) && triggers_bind(db, " after rename", err);
    txn_stmt_end(db, ok);
    return ok;
}
