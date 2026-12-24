/* CREATE TABLE as written, kept and changed by ALTER TABLE: see def_text.h. */
#include <stdlib.h>
#include <string.h>

#include "def_text.h"
#include "dml.h"
#include "fkey.h"
#include "parser.h"
#include "store.h"

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* Does c say everything about t's generated columns? (embed(x) stands for
 * the default model of its time; the catalog keeps its name.) */
static bool says_models(const Table *t, const CreateTable *c) {
    for (int i = 0; i < c->ncols && i < t->ncols; i++) {
        if (c->cols[i].gen_sql && strcmp(c->cols[i].gen_sql, t->cols[i].gen_sql) != 0) return false;
    }
    return true;
}

void table_text_keep(Table *t, const char *src, const CreateTable *c) {
    if (t->temp || c->end <= c->name_off || !says_models(t, c)) return;
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "CREATE TABLE ");
    sb_append(&sb, src + c->name_off, c->end - c->name_off);
    t->sql = sb_take(&sb);
}

/* The keywords that SQLite's tokenizer knows, also those that may be names. */
static bool is_keyword(const char *s, size_t n) {
    static const char words[] =
        " ABORT ACTION ADD AFTER ALL ALTER ALWAYS ANALYZE AND AS ASC ATTACH AUTOINCREMENT BEFORE BEGIN BETWEEN BY CASCADE CASE CAST CHECK "
        "COLLATE COLUMN COMMIT CONFLICT CONSTRAINT CREATE CROSS CURRENT CURRENT_DATE CURRENT_TIME CURRENT_TIMESTAMP DATABASE DEFAULT "
        "DEFERRABLE DEFERRED DELETE DESC DETACH DISTINCT DO DROP EACH ELSE END ESCAPE EXCEPT EXCLUDE EXCLUSIVE EXISTS EXPLAIN FAIL FILTER "
        "FIRST FOLLOWING FOR FOREIGN FROM FULL GENERATED GLOB GROUP GROUPS HAVING IF IGNORE IMMEDIATE IN INDEX INDEXED INITIALLY INNER "
        "INSERT INSTEAD INTERSECT INTO IS ISNULL JOIN KEY LAST LEFT LIKE LIMIT MATCH MATERIALIZED NATURAL NO NOT NOTHING NOTNULL NULL "
        "NULLS OF OFFSET ON OR ORDER OTHERS OUTER OVER PARTITION PLAN PRAGMA PRECEDING PRIMARY QUERY RAISE RANGE RECURSIVE REFERENCES "
        "REGEXP REINDEX RELEASE RENAME REPLACE RESTRICT RETURNING RIGHT ROLLBACK ROW ROWS SAVEPOINT SELECT SET TABLE TEMP TEMPORARY THEN "
        "TIES TO TRANSACTION TRIGGER UNBOUNDED UNION UNIQUE UPDATE USING VACUUM VALUES VIEW VIRTUAL WHEN WHERE WINDOW WITH WITHOUT ";
    for (const char *w = words + 1; *w;) {
        const char *end = strchr(w, ' ');
        if ((size_t)(end - w) == n && ascii_casecmp_n(w, n, s, n) == 0) return true;
        w = end + 1;
    }
    return false;
}

static void put_ident(StrBuf *sb, const char *s) {
    size_t n = 0;
    while ((s[n] >= '0' && s[n] <= '9') || (s[n] >= 'a' && s[n] <= 'z') || (s[n] >= 'A' && s[n] <= 'Z') || s[n] == '_') n++;
    if (n && !s[n] && !(s[0] >= '0' && s[0] <= '9') && !is_keyword(s, n)) sb_puts(sb, s);
    else sb_quoted(sb, s);
}

void table_text_of_query(Table *t) {
    if (t->temp) return;
    size_t width = strlen(t->name) + 2; /* (SQLite's measure of a line that is short enough) */
    for (const char *q = t->name; (q = strchr(q, '"')); q++) width++;
    for (int i = 0; i < t->ncols; i++) {
        width += strlen(t->cols[i].name) + 7;
        for (const char *q = t->cols[i].name; (q = strchr(q, '"')); q++) width++;
    }
    StrBuf sb;
    sb_init(&sb);
    sb_puts(&sb, "CREATE TABLE ");
    put_ident(&sb, t->name);
    sb_putc(&sb, '(');
    for (int i = 0; i < t->ncols; i++) {
        const char *type = t->cols[i].decl_type;
        sb_puts(&sb, width < 50 ? (i ? "," : "") : i ? ",\n  " : "\n  ");
        put_ident(&sb, t->cols[i].name);
        if (type && type[0]) sb_printf(&sb, " %s", type);
    }
    sb_puts(&sb, width < 50 ? ")" : "\n)");
    t->sql = sb_take(&sb);
}

const CreateTable *table_text_parsed(Db *db, const char *sql, DbError *err) {
    const Stmt *st = parse_statement(&db->stmt_arena, sql, strlen(sql), err);
    if (st && st->kind == ST_CREATE_TABLE && !st->create->module && !st->create->as_query) return st->create;
    if (!err->set) db_error(err, "internal_error", ERR_AT_STATEMENT, "a kept CREATE TABLE could not be read: %s", sql);
    return NULL;
}

Table *table_of_text(const CreateTable *c, DbError *err) {
    Table *t = table_new(c->name);
    if (table_define(t, c, err) && (!c->strict || table_set_strict(t, err))) return t;
    table_free(t);
    return NULL;
}

/* Does the text say the same as the catalog? */
static bool describes(Db *db, const char *sql, const Table *t) {
    DbError err = {0};
    const CreateTable *c = table_text_parsed(db, sql, &err);
    Table *made = c && says_models(t, c) ? table_of_text(c, &err) : NULL;
    if (!made) return false;
    StrBuf a, b;
    sb_init(&a);
    sb_init(&b);
    schema_table_sql(&a, made);
    schema_table_sql(&b, t);
    const bool ok = strcmp(sb_cstr(&a), sb_cstr(&b)) == 0;
    sb_free(&a);
    sb_free(&b);
    table_free(made);
    return ok;
}

void table_text_set(Db *db, Table *t, char *fresh) {
    free(t->sql);
    t->sql = describes(db, fresh, t) ? fresh : NULL;
    if (!t->sql) free(fresh);
}

/* text[0, from) + mid + text[to, …), malloc'd. */
static char *spliced(const char *text, uint32_t from, const char *mid, uint32_t n, uint32_t to) {
    StrBuf sb;
    sb_init(&sb);
    sb_append(&sb, text, from);
    sb_append(&sb, mid, n);
    sb_puts(&sb, text + to);
    return sb_take(&sb);
}

void table_text_added(Db *db, Table *t, const char *def, uint32_t n) {
    DbError err = {0};
    const CreateTable *c = t->sql ? table_text_parsed(db, t->sql, &err) : NULL;
    if (!c) return;
    char *with = spliced(", ", 2, def, n, 2);
    table_text_set(db, t, spliced(t->sql, c->cons_at, with, n + 2, c->cons_at));
    free(with);
}

void table_text_dropped(Db *db, Table *t, int col) {
    DbError err = {0};
    const CreateTable *c = t->sql ? table_text_parsed(db, t->sql, &err) : NULL;
    if (!c || col >= c->ncols) return;
    const bool last = col == c->ncols - 1;
    const uint32_t from = last && col ? c->cols[col - 1].end : c->cols[col].off;
    table_text_set(db, t, spliced(t->sql, from, "", 0, last ? c->cons_at : c->cols[col + 1].off));
}

/* Adds the places of `old`, a column of the table of text c. */
static void column_places(const char *sql, const CreateTable *c, const char *old, NamePlaces *p) {
    for (int i = 0; i < c->ncols; i++) {
        if (same(c->cols[i].name, old)) vec_push(p, name_place(sql, c->cols[i].off));
    }
    for (int i = 0; i < c->nkeys; i++) {
        for (int k = 0; k < c->keys[i].n; k++) {
            if (same(c->keys[i].cols[k], old)) vec_push(p, name_place(sql, c->keys[i].offs[k]));
        }
    }
    for (int i = 0; i < c->nfks; i++) {
        for (int k = 0; k < c->fks[i].n; k++) {
            if (same(c->fks[i].cols[k], old)) vec_push(p, name_place(sql, c->fks[i].offs[k]));
        }
    }
}

/* … and those in the CHECKs and generated columns. */
static void expr_places(const char *sql, const CreateTable *c, const char *old, bool table, NamePlaces *p) {
    for (int i = 0; i < c->nchecks; i++) expr_names(sql, c->check_offs[i], c->check_offs[i] + (uint32_t)strlen(c->checks[i]), old, table, p);
    for (int i = 0; i < c->ncols; i++) {
        const char *g = c->cols[i].gen_sql;
        if (g) expr_names(sql, c->cols[i].gen_expr_off, c->cols[i].gen_expr_off + (uint32_t)strlen(g), old, table, p);
    }
}

/* The places in REFERENCES of the table that was called parent. */
static void parent_places(const char *sql, const CreateTable *c, const char *parent, const char *column, NamePlaces *p) {
    for (int i = 0; i < c->nfks; i++) {
        const FkDef *f = &c->fks[i];
        if (!same(f->parent, parent)) continue;
        if (!column) vec_push(p, name_place(sql, f->parent_off));
        for (int k = 0; column && k < f->nto; k++) {
            if (same(f->to[k], column)) vec_push(p, name_place(sql, f->to_offs[k]));
        }
    }
}

void table_texts_renamed(Db *db, const Table *t, const char *old, bool table, const NewName *to) {
    const char *self = arena_strndup(&db->stmt_arena, t->name, strlen(t->name)), *was = table ? old : self;
    VEC(const char *) names = {0}; /* (table_for_write changes the catalog) */
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const Table *c = e->value;
        bool hit = c == t;
        for (size_t i = 0; i < c->fkeys.len && !hit; i++) hit = same(c->fkeys.items[i].parent, self);
        if (hit && c->sql) vec_push(&names, arena_strndup(&db->stmt_arena, c->name, strlen(c->name)));
    }
    for (size_t i = 0; i < names.len; i++) {
        Table *c = db_table(db, names.items[i]);
        DbError err = {0};
        const CreateTable *def = c && c->sql ? table_text_parsed(db, c->sql, &err) : NULL;
        if (!def) continue;
        NamePlaces p = {0};
        if (same(c->name, self)) {
            if (table) vec_push(&p, name_place(c->sql, def->name_off));
            else column_places(c->sql, def, old, &p);
            expr_places(c->sql, def, old, table, &p);
        }
        parent_places(c->sql, def, was, table ? NULL : old, &p);
        if (!p.len) continue;
        c = table_for_write(db, c);
        table_text_set(db, c, text_renamed(c->sql, &p, to));
    }
    vec_free(&names);
}
