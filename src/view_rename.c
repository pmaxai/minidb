/* ALTER TABLE and the views that read the table: as in SQLite, RENAME
 * COLUMN and RENAME TO change the names in their texts, and DROP COLUMN is
 * refused while one reads the column. Which names mean it is found by
 * binding each view once without rows (Db.dry) while NameProbe collects
 * their places. */
#include <stdlib.h>
#include <string.h>

#include "exec_int.h"
#include "lexer.h"
#include "parser.h"

_Thread_local NameProbe *name_probe;

/* The places in v's text of the probe's names; false if v does not bind. */
static bool probe_view(Db *db, const Table *v, NameProbe *p, const char *when, DbError *err) {
    DbError inner = {0};
    Stmt *st = parse_statement(&db->stmt_arena, v->view_sql, strlen(v->view_sql), &inner);
    bool ok = st && st->kind == ST_CREATE_VIEW;
    if (ok) {
        Output scratch;
        out_init(&scratch, NULL, true);
        name_probe = p;
        db->dry++;
        ok = exec_select(db, st->view->select, &scratch, &inner);
        db->dry--;
        name_probe = NULL;
        out_free(&scratch);
    }
    if (!ok) {
        db_error(err, "syntax_error", ERR_AT_STATEMENT, "error in view %s%s: %s", v->name, when, inner.message);
        db_error_hint(err, "DROP VIEW %s, or make what it reads again, before you change the tables", v->name);
    }
    return ok;
}

static int by_place(const void *a, const void *b) {
    const uint32_t x = *(const uint32_t *)a & ~PLACE_FROM, y = *(const uint32_t *)b & ~PLACE_FROM;
    return (x > y) - (x < y);
}

/* The token at `at` that names the column (of [[schema.]table.]column) or,
 * with table, the table. */
static Token name_token(const char *text, uint32_t at, bool table, bool in_from) {
    Lexer lx;
    lexer_init(&lx, text, strlen(text));
    lx.pos = at;
    Token t = lexer_next(&lx), before = t;
    for (;;) {
        const Lexer save = lx;
        const Token dot = lexer_next(&lx);
        if (dot.kind != TK_OP || dot.n != 1 || dot.p[0] != '.') {
            lx = save;
            break;
        }
        before = t;
        t = lexer_next(&lx);
    }
    return table && !in_from ? before : t;
}

char *names_replaced(const char *text, NameProbe *p, const char *new_name) {
    if (p->places.len > 1) qsort(p->places.items, p->places.len, sizeof *p->places.items, by_place);
    StrBuf sb;
    sb_init(&sb);
    size_t done = 0;
    for (size_t i = 0; i < p->places.len; i++) {
        const uint32_t at = p->places.items[i] & ~PLACE_FROM;
        if (i && p->places.items[i] == p->places.items[i - 1]) continue;
        const Token t = name_token(text, at, p->col < 0, (p->places.items[i] & PLACE_FROM) != 0);
        if (t.off < done || (t.kind != TK_IDENT && t.kind != TK_QIDENT)) continue;
        sb_append(&sb, text + done, t.off - done);
        if (p->col < 0 || t.kind == TK_QIDENT) sb_quoted(&sb, new_name); /* (as SQLite) */
        else sb_name(&sb, new_name);
        done = t.off + t.n;
    }
    sb_puts(&sb, text + done);
    return sb_take(&sb);
}

const char *name_written(Arena *a, const char *text, NameProbe *p) {
    if (p->places.len > 1) qsort(p->places.items, p->places.len, sizeof *p->places.items, by_place);
    const uint32_t at = p->places.items[0] & ~PLACE_FROM;
    const Token t = name_token(text, at, false, false);
    return arena_strndup(a, text + at, t.off + t.n - at);
}

typedef VEC(Table *) Views;

static Views all_views(Db *db) {
    Views v = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        if (((Table *)e->value)->view_sql) vec_push(&v, e->value);
    }
    return v;
}

bool views_rename(Db *db, const Table *t, int col, const char *new_name, DbError *err) {
    Views views = all_views(db);
    char **fresh = xcalloc(views.len + 1, sizeof *fresh);
    bool ok = true;
    for (size_t i = 0; i < views.len && ok; i++) {
        NameProbe p = {.t = t, .col = col};
        ok = probe_view(db, views.items[i], &p, "", err);
        if (ok && p.places.len) fresh[i] = names_replaced(views.items[i]->view_sql, &p, new_name);
        vec_free(&p.places);
    }
    for (size_t i = 0; i < views.len; i++) {
        if (ok && fresh[i]) {
            Table *v = table_for_write(db, views.items[i]);
            free(v->view_sql);
            v->view_sql = fresh[i];
            table_touch(v);
        } else {
            free(fresh[i]);
        }
    }
    free(fresh);
    vec_free(&views);
    return ok;
}

bool views_bind(Db *db, const char *when, DbError *err) {
    Views views = all_views(db);
    bool ok = true;
    for (size_t i = 0; i < views.len && ok; i++) {
        NameProbe none = {0};
        ok = probe_view(db, views.items[i], &none, when, err);
    }
    vec_free(&views);
    return ok;
}

bool views_exist(Db *db) {
    Views views = all_views(db);
    const bool any = views.len > 0;
    vec_free(&views);
    return any;
}

bool views_drop_ok(Db *db, const Table *t, int col, uint32_t off, DbError *err) {
    Views views = all_views(db);
    bool ok = true;
    for (size_t i = 0; i < views.len && ok; i++) {
        NameProbe p = {.t = t, .col = col};
        ok = probe_view(db, views.items[i], &p, "", err);
        if (ok && p.places.len) {
            ok = db_error(err, "syntax_error", off, "error in view %s after drop column: no such column: %s", views.items[i]->name,
                          t->cols[col].name);
            db_error_hint(err, "DROP VIEW %s first: it reads %s.%s", views.items[i]->name, t->name, t->cols[col].name);
        }
        vec_free(&p.places);
    }
    vec_free(&views);
    return ok;
}
