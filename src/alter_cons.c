/* ALTER TABLE … ADD [CONSTRAINT x] CHECK (…), DROP CONSTRAINT x and
 * ALTER c SET / DROP NOT NULL, as SQLite has them: the change is made in the
 * table's CREATE text, which then says what the table's constraints are. */
#include <stdlib.h>
#include <string.h>

#include "def_text.h"
#include "exec_int.h"
#include "lexer.h"

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* text without the constraint at sp, as SQLite cuts it out: with the comma
 * before it or the space around it (malloc'd). */
static char *without(const char *text, const ConsSpan *sp) {
    Lexer lx;
    lexer_init(&lx, text, strlen(text));
    Token before = {0}, t = lexer_next(&lx);
    for (; t.off < sp->from && t.kind != TK_EOF; t = lexer_next(&lx)) before = t;
    while (t.off < sp->to && t.kind != TK_EOF) t = lexer_next(&lx);
    const bool last = tok_is_op(&t, ",") || tok_is_op(&t, ")");
    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, text, before.off + before.n - (last && tok_is_op(&before, ",")));
    if (!last) sb_putc(&sb, ' ');
    sb_puts(&sb, text + t.off);
    return sb_take(&sb);
}

/* text with `what` before the character at `at` (malloc'd). */
static char *with(const char *text, uint32_t at, const char *sep, const char *what, uint32_t n) {
    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, text, at);
    sb_puts(&sb, sep);
    sb_append(&sb, what, n);
    sb_puts(&sb, text + at);
    return sb_take(&sb);
}

static const ConsSpan *not_null_of(const CreateTable *c, int col) {
    for (int i = 0; i < c->nspans; i++) {
        if (c->spans[i].col == col && c->spans[i].kind == CK_NOT_NULL) return &c->spans[i];
    }
    return NULL;
}

static const ConsSpan *span_named(const CreateTable *c, const char *name) {
    for (int i = 0; i < c->nspans; i++) {
        if (c->spans[i].name && same(c->spans[i].name, name)) return &c->spans[i];
    }
    return NULL;
}

static bool no_such_constraint(const Table *t, const CreateTable *c, const AlterTable *al, DbError *err) {
    db_error(err, "syntax_error", al->cons_off, "no such constraint: %s", al->cons_name);
    StrBuf sb;
    sb_init(&sb);
    for (int i = 0; i < c->nspans; i++) {
        if (c->spans[i].name) sb_printf(&sb, "%s%s", sb.len ? ", " : "", c->spans[i].name);
    }
    if (sb.len) db_error_hint(err, "constraints of %s with a name: %s", t->name, sb_cstr(&sb));
    else db_error_hint(err, "no constraint of %s has a name; see its text: SELECT sql FROM sqlite_schema WHERE name = '%s'", t->name, t->name);
    sb_free(&sb);
    return false;
}

/* The text after al's change, malloc'd; NULL with the error. */
static char *changed_text(Db *db, const Table *t, const AlterTable *al, const char *src, const char *sql, DbError *err) {
    const CreateTable *c = table_text_parsed(db, sql, err);
    if (!c) return NULL;
    if (al->cons == AC_ADD_CHECK) {
        if (!al->cons_name || !span_named(c, al->cons_name)) return with(sql, c->close_at, ", ", src + al->from, al->to - al->from);
        db_error(err, "syntax_error", al->cons_off, "constraint %s already exists", al->cons_name);
        db_error_hint(err, "choose another name, or ALTER TABLE %s DROP CONSTRAINT %s first", t->name, al->cons_name);
        return NULL;
    }
    if (al->cons == AC_DROP) {
        const ConsSpan *sp = span_named(c, al->cons_name);
        if (!sp) return no_such_constraint(t, c, al, err), NULL;
        if (sp->kind != CK_KEY && sp->kind != CK_NULL) return without(sql, sp);
        db_error(err, "syntax_error", al->cons_off, "constraint may not be dropped: %s", al->cons_name);
        db_error_hint(err, "only CHECK, NOT NULL and REFERENCES constraints can be dropped; else: CREATE TABLE new (…), INSERT INTO new SELECT … FROM %s, DROP TABLE %s, "
                           "ALTER TABLE new RENAME TO %s", t->name, t->name, t->name);
        return NULL;
    }
    const int col = table_find_column(t, al->column);
    if (col < 0) {
        db_error(err, "no_such_column", al->column_off, "no such column: %s", al->column);
        column_list_hint(err, t, al->column);
        return NULL;
    }
    const ConsSpan *now = not_null_of(c, col);
    char *text = now ? without(sql, now) : xstrndup(sql, strlen(sql));
    if (al->cons == AC_DROP_NOT_NULL) return text;
    c = table_text_parsed(db, text, err);
    char *fresh = c ? with(text, c->cols[col].end, " ", src + al->from, al->to - al->from) : NULL;
    free(text);
    return fresh;
}

#define SWAP(T, a, b) \
    do {              \
        T was = (a);  \
        (a) = (b);    \
        (b) = was;    \
    } while (0)

/* The constraints that ALTER TABLE changes, from one table of the same columns to the other. */
static void swap_constraints(Table *a, Table *b) {
    SWAP(TableCheck *, a->checks, b->checks);
    SWAP(int, a->nchecks, b->nchecks);
    SWAP(bool, a->conflicts, b->conflicts);
    SWAP(ForeignKey *, a->fkeys.items, b->fkeys.items);
    SWAP(size_t, a->fkeys.len, b->fkeys.len);
    SWAP(size_t, a->fkeys.cap, b->fkeys.cap);
    for (int i = 0; i < a->ncols; i++) {
        SWAP(bool, a->cols[i].not_null, b->cols[i].not_null);
        SWAP(unsigned char, a->cols[i].nn_conflict, b->cols[i].nn_conflict);
    }
}

/* Do the rows that are there keep t's NOT NULLs and CHECKs? */
static bool rows_hold(Db *db, Table *t, const SourceList *sl, uint32_t off, DbError *err) {
    Cons cs;
    if (!t->rows.len) return true;
    if (!cons_prepare(db, t, sl, &cs, err)) return false;
    Value *vals = arena_alloc(&db->stmt_arena, sizeof(Value) * ((size_t)t->ncols + 1));
    for (size_t r = 0; r < t->rows.len; r++) {
        memcpy(vals, t->rows.items[r]->vals, sizeof(Value) * (size_t)t->ncols);
        if (cons_row_checks(&cs, vals, t->rows.items[r]->rowid, OC_ABORT, off, err) == 1) continue;
        if (strstr(err->code, "violation") == NULL) return false;
        char hint[sizeof err->hint];
        memcpy(hint, err->hint, sizeof hint);
        hint[sizeof hint - 1] = 0;
        db_error_hint(err, "a row that is there breaks it: %s", hint);
        return false;
    }
    return true;
}

bool alter_constraint(Db *db, Table *t, const AlterTable *al, const char *src, Output *out, DbError *err) {
    SourceList sl = {0};
    Source one = {.t = t, .name = t->name};
    sl.src = &one, sl.n = 1, sl.width = t->ncols + 1;
    if (al->cons == AC_ADD_CHECK) {
        ColumnDef none = {0};
        const char *check = al->check;
        uint32_t at = al->check_off;
        const CreateTable c = {.cols = &none, .ncols = 1, .checks = &check, .check_offs = &at, .nchecks = 1};
        if (!added_exprs_ok(db, &sl, &c, err)) return false;
    }
    StrBuf made_up; /* (a table without a text of its own) */
    sb_init(&made_up);
    if (!t->sql) schema_table_sql(&made_up, t);
    char *fresh = changed_text(db, t, al, src, t->sql ? t->sql : sb_cstr(&made_up), err);
    sb_free(&made_up);
    const CreateTable *c = fresh ? table_text_parsed(db, fresh, err) : NULL;
    Table *made = c ? table_of_text(c, err) : NULL;
    if (!made) {
        free(fresh);
        return false;
    }
    swap_constraints(t, made);
    const bool ok = al->cons == AC_DROP || al->cons == AC_DROP_NOT_NULL || rows_hold(db, t, &sl, al->table_off, err);
    if (ok) {
        free(t->sql);
        t->sql = fresh;
    } else {
        swap_constraints(t, made);
        free(fresh);
    }
    table_free(made);
    if (ok) out_changes(out, 0);
    return ok;
}
