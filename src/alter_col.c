/* ALTER TABLE … RENAME [COLUMN] a TO b and DROP [COLUMN] a (see exec_int.h).
 * CHECK texts name columns, so renames rewrite them token by token; keys,
 * indexes and vector indexes refer to columns by number. */
#include "xindex.h"
#include "exec_int.h"
#include "fkey.h"
#include "rows.h"
#include "lexer.h"
#include "trigger.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* The name a TK_IDENT / TK_QIDENT token stands for (quotes removed). */
static char *tok_name(Arena *a, const Token *tk) {
    if (tk->kind == TK_IDENT) return arena_strndup(a, tk->p, tk->n);
    if (tk->n < 2) return arena_strndup(a, "", 0);
    StrBuf sb;
    sb_init(&sb);
    char q = tk->p[0] == '[' ? ']' : tk->p[0];
    for (uint32_t i = 1; i + 1 < tk->n; i++) {
        sb_putc(&sb, tk->p[i]);
        if (tk->p[i] == q && i + 2 < tk->n && tk->p[i + 1] == q) i++;
    }
    char *s = arena_strndup(a, sb.buf ? sb.buf : "", sb.len);
    sb_free(&sb);
    return s;
}

/* Is tk, the token after prev, a name of something else than a column: a
 * function, a collation, the type of a CAST? */
static bool other_name(const Lexer *at, const Token *prev, const Token *tk) {
    if (tok_is_kw(prev, "COLLATE") || tok_is_kw(prev, "AS")) return true;
    Lexer lx = *at;
    const Token nx = lexer_next(&lx);
    return tk->kind == TK_IDENT && nx.kind == TK_OP && nx.n == 1 && nx.p[0] == '(';
}

/* Walks the names in a CHECK text: counts references to column col of t
 * (*hits) and to its other columns (*others). With new_name, returns the
 * text with references to col renamed (malloc'd), else NULL. */
static char *scan_check(Arena *a, const Table *t, const char *text, int col, const char *new_name, int *hits,
                        int *others) {
    Lexer lx;
    lexer_init(&lx, text, strlen(text));
    StrBuf sb;
    sb_init(&sb);
    size_t done = 0;
    *hits = *others = 0;
    Token prev = {0};
    for (Token tk = lexer_next(&lx), next; tk.kind != TK_EOF && tk.kind != TK_ERROR; tk = next) {
        const Token before = prev;
        const Lexer here = lx;
        next = lexer_next(&lx);
        prev = tk;
        if ((tk.kind != TK_IDENT && tk.kind != TK_QIDENT) || other_name(&here, &before, &tk)) continue;
        int c = table_find_column(t, tok_name(a, &tk));
        if (c < 0) continue;
        if (c != col) {
            (*others)++;
            continue;
        }
        (*hits)++;
        if (!new_name) continue;
        sb_append(&sb, text + done, tk.off - done);
        sb_name(&sb, new_name);
        done = tk.off + tk.n;
    }
    if (!new_name) {
        sb_free(&sb);
        return NULL;
    }
    sb_puts(&sb, text + done);
    return sb_take(&sb);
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
    if (!triggers_rename(db, t, col, al->new_name, err) || !views_rename(db, t, col, al->new_name, err)) return false;
    for (int i = 0; i < t->nchecks; i++) {
        int hits, others;
        char *fresh = scan_check(&db->stmt_arena, t, t->checks[i].sql, col, al->new_name, &hits, &others);
        free(t->checks[i].sql);
        t->checks[i].sql = fresh;
    }
    for (int i = 0; i < t->ncols; i++) { /* generated column expressions */
        if (!t->cols[i].gen_sql) continue;
        int hits, others;
        char *fresh = scan_check(&db->stmt_arena, t, t->cols[i].gen_sql, col, al->new_name, &hits, &others);
        free(t->cols[i].gen_sql);
        t->cols[i].gen_sql = fresh;
    }
    for (size_t i = 0; i < t->xindexes.len; i++) { /* index expressions and WHEREs, as SQLite rewrites them */
        XIndex *x = &t->xindexes.items[i];
        char *fresh = xindex_rename_column(x, t->cols[col].name, al->new_name);
        free(x->sql);
        x->sql = fresh;
    }
    fk_rename(db, t, t->cols[col].name, al->new_name);
    free(t->cols[col].name);
    t->cols[col].name = xstrndup(al->new_name, strlen(al->new_name));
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
        scan_check(&db->stmt_arena, t, t->checks[i].sql, col, NULL, &hits, &others);
        if (hits && (t->checks[i].col == CHECK_ANYWHERE ? others > 0 : t->checks[i].col != col)) {
            return db_error(err, "syntax_error", off, "error in table %s after drop column: no such column: %s",
                            t->name, name);
        }
    }
    for (int i = 0; i < t->ncols; i++) {
        if (i == col || !t->cols[i].gen_sql) continue;
        int hits, others;
        scan_check(&db->stmt_arena, t, t->cols[i].gen_sql, col, NULL, &hits, &others);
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
        if (c.col == CHECK_ANYWHERE) scan_check(&db->stmt_arena, t, c.sql, col, NULL, &hits, &others);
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
    out_changes(out, 0);
    return true;
}
