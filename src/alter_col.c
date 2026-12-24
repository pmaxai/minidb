/* ALTER TABLE … RENAME [COLUMN] a TO b and DROP [COLUMN] a (see exec_int.h).
 * CHECK texts name columns, so renames rewrite them token by token; keys,
 * indexes and vector indexes refer to columns by number. */
#include "def_text.h"
#include "xindex.h"
#include "exec_int.h"
#include "fkey.h"
#include "rows.h"
#include "trigger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Counts what a CHECK or generated column's text reads: column col of t
 * (*hits) and its other columns (*others). */
static void count_names(const Table *t, const char *text, int col, int *hits, int *others) {
    *hits = *others = 0;
    for (int c = 0; c < t->ncols; c++) {
        NamePlaces p = {0};
        expr_names(text, 0, UINT32_MAX, t->cols[c].name, false, &p);
        *(c == col ? hits : others) += (int)p.len;
        vec_free(&p);
    }
}

static void index_renamed(char **sql, const char *old, bool table, const NewName *to) {
    if (!*sql) return;
    char *fresh = index_text_renamed(*sql, old, table, to);
    free(*sql);
    *sql = fresh;
}

void alter_texts(Table *t, const char *old, bool table, const NewName *to) {
    for (int i = 0; i < t->nchecks; i++) {
        char *fresh = expr_text_renamed(t->checks[i].sql, old, table, to);
        free(t->checks[i].sql);
        t->checks[i].sql = fresh;
    }
    for (int i = 0; i < t->ncols; i++) { /* generated column expressions */
        if (!t->cols[i].gen_sql) continue;
        char *fresh = expr_text_renamed(t->cols[i].gen_sql, old, table, to);
        free(t->cols[i].gen_sql);
        t->cols[i].gen_sql = fresh;
    }
    for (size_t i = 0; i < t->xindexes.len; i++) index_renamed(&t->xindexes.items[i].sql, old, table, to);
    for (size_t i = 0; i < t->keys.len; i++) index_renamed(&t->keys.items[i].sql, old, table, to);
    for (size_t i = 0; i < t->indexes.len; i++) index_renamed(&t->indexes.items[i].sql, old, table, to);
}

static int find_col(const Table *t, const AlterTable *al, DbError *err) {
    int col = table_find_column(t, al->column);
    if (col < 0) {
        db_error(err, "no_such_column", al->column_off, "no such column: \"%s\"", al->column);
        column_list_hint(err, t, al->column);
    }
    return col;
}

bool alter_rename_column(Db *db, Table *t, const AlterTable *al, Output *out, DbError *err) {
    int col = find_col(t, al, err);
    if (col < 0) return false;
    int other = table_find_column(t, al->new_name);
    if (other >= 0 && other != col) {
        db_error(err, "syntax_error", al->new_name_off, "duplicate column name: %s", al->new_name);
        db_error_hint(err, "expected a name no other column of %s has, found '%s'", t->name, al->new_name);
        return false;
    }
    const NewName to = {al->new_name, al->new_quoted};
    if (!triggers_rename(db, t, col, &to, err) || !views_rename(db, t, col, &to, err)) return false;
    alter_texts(t, t->cols[col].name, false, &to);
    fk_rename(db, t, t->cols[col].name, al->new_name);
    char *old = t->cols[col].name;
    t->cols[col].name = xstrndup(al->new_name, strlen(al->new_name));
    table_texts_renamed(db, t, old, false, &to);
    free(old);
    out_changes(out, 0);
    return true;
}

static bool key_has(const TableKey *k, int col) {
    for (int j = 0; j < k->n; j++)
        if (k->cols[j] == col) return true;
    return false;
}

static void key_shift(TableKey *k, int col) {
    for (int j = 0; j < k->n; j++)
        if (k->cols[j] > col) k->cols[j]--;
}

/* SQLite refuses to drop a column that the rest of the schema uses. */
static bool drop_allowed(Db *db, const Table *t, int col, const AlterTable *al, DbError *err) {
    uint32_t off = al->column_off;
    const char *name = t->cols[col].name;
    if (t->ncols == 1) {
        return db_error(err, "syntax_error", off, "cannot drop column \"%s\": no other columns exist", name);
    }
    int others = 0; /* columns that are written */
    for (int i = 0; i < t->ncols; i++) others += i != col && !t->cols[i].gen_sql;
    if (!others) {
        return db_error(err, "syntax_error", off, "error in table %s after drop column: must have at least one non-generated column", t->name);
    }
    if (t->ipk == col) return db_error(err, "syntax_error", off, "cannot drop PRIMARY KEY column: \"%s\"", name);
    for (size_t i = 0; i < t->keys.len; i++) {
        const TableKey *k = &t->keys.items[i];
        if (!key_has(k, col)) continue;
        if (k->name) {
            return db_error(err, "syntax_error", off, "error in index %s after drop column: no such column: %s",
                            k->name, name);
        }
        return db_error(err, "syntax_error", off, "cannot drop %s column: \"%s\"",
                        k->primary ? "PRIMARY KEY" : "UNIQUE", name);
    }
    for (size_t i = 0; i < t->indexes.len; i++) {
        const TableKey *k = &t->indexes.items[i];
        if (key_has(k, col)) {
            return db_error(err, "syntax_error", off, "error in index %s after drop column: no such column: %s",
                            k->name ? k->name : "?", name);
        }
    }
    for (size_t i = 0; i < t->xindexes.len; i++) {
        const XIndex *x = &t->xindexes.items[i];
        if (xindex_reads(db, t, x, name)) {
            return db_error(err, "syntax_error", off, "error in index %s after drop column: no such column: %s", x->name,
                            name);
        }
    }
    const char *vi = vindex_on_column(db, t->name, col);
    if (vi) {
        return db_error(err, "syntax_error", off,
                        "error in index %s after drop column: no such column: %s", vi, name);
    }
    for (int i = 0; i < t->nchecks; i++) {
        int hits, others;
        count_names(t, t->checks[i].sql, col, &hits, &others);
        if (hits && (t->checks[i].col == CHECK_ANYWHERE ? others > 0 : t->checks[i].col != col)) {
            return db_error(err, "syntax_error", off, "error in table %s after drop column: no such column: %s",
                            t->name, name);
        }
    }
    for (int i = 0; i < t->ncols; i++) {
        if (i == col || !t->cols[i].gen_sql) continue;
        int hits, others;
        count_names(t, t->cols[i].gen_sql, col, &hits, &others);
        if (hits) {
            return db_error(err, "syntax_error", off, "error in table %s after drop column: no such column: %s",
                            t->name, name);
        }
    }
    return true;
}

bool alter_drop_column(Db *db, Table *t, const AlterTable *al, Output *out, DbError *err) {
    int col = find_col(t, al, err);
    if (col < 0) return false;
    if (!drop_allowed(db, t, col, al, err)) {
        if (!err->hint[0]) {
            db_error_hint(err, "expected a column that no PRIMARY KEY, UNIQUE, index, CHECK on several columns, "
                               "generated column or vector index uses, found '%s'",
                          t->cols[col].name);
        }
        return false;
    }
    if (!fk_drop_column_ok(t, col, al->column_off, err) || !triggers_drop_ok(db, t, col, al->column_off, err) || !views_drop_ok(db, t, col, al->column_off, err)) return false;
    fk_column_gone(t, col);
    /* its own CHECKs go with it (as far as is known, else those that name only it) */
    int keep = 0;
    for (int i = 0; i < t->nchecks; i++) {
        TableCheck c = t->checks[i];
        int hits = c.col == col, others;
        if (c.col == CHECK_ANYWHERE) count_names(t, c.sql, col, &hits, &others);
        if (hits) {
            free(c.sql);
            continue;
        }
        c.col -= c.col > col;
        t->checks[keep++] = c;
    }
    t->nchecks = keep;
    int old_n = t->ncols;
    Value *vals = arena_alloc(&db->stmt_arena, sizeof(Value) * (size_t)old_n);
    Column gone = t->cols[col];
    memmove(&t->cols[col], &t->cols[col + 1], sizeof(Column) * (size_t)(old_n - col - 1));
    t->ncols = old_n - 1;
    rows_writable(t);
    for (size_t r = 0; r < t->rows.len; r++) {
        const Row *row = t->rows.items[r];
        memcpy(vals, row->vals, sizeof(Value) * (size_t)col);
        memcpy(vals + col, row->vals + col + 1, sizeof(Value) * (size_t)(old_n - col - 1));
        Row *fresh = row_new(t, vals, row->rowid); /* copies out of the old row first */
        rows_gone(t, t->rows.items[r]);
        rows_put(t, fresh);
        t->rows.items[r] = fresh;
    }
    table_log_all(t);
    table_touch(t);
    free(gone.name);
    free(gone.decl_type);
    free(gone.default_sql);
    free(gone.gen_sql);
    free(gone.gen_model);
    free(gone.gen_fp);
    if (t->ipk > col) t->ipk--;
    for (size_t i = 0; i < t->keys.len; i++) key_shift(&t->keys.items[i], col);
    for (size_t i = 0; i < t->indexes.len; i++) key_shift(&t->indexes.items[i], col);
    for (size_t i = 0; i < t->auto_keys.len; i++) table_key_free(&t->auto_keys.items[i]);
    t->auto_keys.len = 0; /* automatic indexes are made again when wanted */
    vindex_shift_column(db, t->name, col);
    table_text_dropped(db, t, col);
    out_changes(out, 0);
    return true;
}
