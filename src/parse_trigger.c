/* CREATE TRIGGER and DROP TRIGGER (lang_createtrigger.html). */
#include <stdlib.h>
#include <string.h>

#include "parse_int.h"
#include "parser.h"
#include "util.h"

/* A trigger's name. CREATE TRIGGER temp.name makes a TEMP one. */
static bool trigger_name(Parser *p, TriggerDef *t, bool create) {
    QualName q;
    if (!parse_qualified(p, &q, "a trigger name", create)) return false;
    t->name = q.name, t->name_off = q.off, t->schema = q.schema;
    if (!t->temp || q.off == q.qual_off) {
        t->temp |= create && q.schema == 't';
        return true;
    }
    db_error(p->err, "syntax_error", q.qual_off, "temporary trigger may not have qualified name");
    db_error_hint(p->err, "expected CREATE TRIGGER name");
    return false;
}

/* UPDATE [OF col, …] */
static bool update_of(Parser *p, TriggerDef *t) {
    t->event = ST_UPDATE;
    if (!accept_kw(p, "OF")) return true;
    VEC(const char *) names = {0};
    VEC(uint32_t) offs = {0};
    do {
        const char *n = NULL;
        uint32_t off = 0;
        if (!parse_name(p, &n, &off, "a column name")) break;
        vec_push(&names, n);
        vec_push(&offs, off);
    } while (accept_op(p, ","));
    t->ncols = (int)names.len;
    t->cols = arena_alloc(p->a, sizeof *t->cols * (names.len + 1));
    t->col_offs = arena_alloc(p->a, sizeof *t->col_offs * (names.len + 1));
    for (size_t i = 0; i < names.len; i++) t->cols[i] = names.items[i], t->col_offs[i] = offs.items[i];
    vec_free(&names);
    vec_free(&offs);
    return !failed(p);
}

static bool event(Parser *p, TriggerDef *t) {
    if (accept_kw(p, "INSERT")) t->event = ST_INSERT;
    else if (accept_kw(p, "DELETE")) t->event = ST_DELETE;
    else if (accept_kw(p, "UPDATE")) return update_of(p, t);
    else return syntax_error(p, "INSERT, UPDATE or DELETE") != NULL;
    return true;
}

/* One statement of the body. */
static Stmt *step(Parser *p) {
    const Token *t = &p->tok;
    if (!tok_is_kw(t, "SELECT") && !tok_is_kw(t, "VALUES") && !tok_is_kw(t, "WITH") && !tok_is_kw(t, "INSERT") && !tok_is_kw(t, "REPLACE") &&
        !tok_is_kw(t, "UPDATE") && !tok_is_kw(t, "DELETE")) {
        return syntax_error(p, "INSERT, UPDATE, DELETE, SELECT or END (a trigger ends with \"; END;\")");
    }
    Stmt *st = parse_one(p);
    if (!st) return NULL;
    const char schema = st->insert ? st->insert->schema : st->update ? st->update->schema : st->del ? st->del->schema : 0;
    const uint32_t off = st->insert ? st->insert->table_off : st->update ? st->update->table_off : st->del ? st->del->table_off : 0;
    if (p->stored && st->insert) st->insert->schema = 'm';
    if (p->stored && st->update) st->update->schema = 'm';
    if (p->stored && st->del) st->del->schema = 'm';
    if (schema) {
        db_error(p->err, "syntax_error", off, "qualified table names are not allowed on INSERT, UPDATE, and DELETE statements within triggers");
        db_error_hint(p->err, "write the table's name without main. in front");
        return NULL;
    }
    if ((st->update && st->update->indexed_by) || (st->del && st->del->indexed_by)) {
        const char *by = st->update ? st->update->indexed_by : st->del->indexed_by;
        db_error(p->err, "syntax_error", st->update ? st->update->indexed_by_off : st->del->indexed_by_off, "the %s clause is not allowed on UPDATE or DELETE statements within triggers", *by ? "INDEXED BY" : "NOT INDEXED");
        db_error_hint(p->err, "leave out INDEXED BY: the index is found without");
        return NULL;
    }
    if (st->nret) {
        db_error(p->err, "syntax_error", st->off, "cannot use RETURNING in a trigger");
        db_error_hint(p->err, "leave out RETURNING: nobody reads the rows there");
        return NULL;
    }
    if (!accept_op(p, ";")) return syntax_error(p, "; after the statement");
    while (accept_op(p, ";")) {}
    return st;
}

TriggerDef *parse_create_trigger(Parser *p, bool temp) {
    TriggerDef *t = arena_alloc(p->a, sizeof *t);
    t->temp = temp;
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "NOT") || !accept_kw(p, "EXISTS")) return syntax_error(p, "NOT EXISTS");
        t->if_not_exists = true;
    }
    if (!trigger_name(p, t, true)) return NULL;
    if (accept_kw(p, "AFTER")) {
        t->time = TR_AFTER;
    } else if (accept_kw(p, "INSTEAD")) {
        if (!accept_kw(p, "OF")) return syntax_error(p, "OF");
        t->time = TR_INSTEAD;
    } else {
        accept_kw(p, "BEFORE"); /* (nothing written: BEFORE) */
    }
    if (!event(p, t)) return NULL;
    if (!accept_kw(p, "ON")) return syntax_error(p, "ON");
    QualName q;
    if (!parse_qualified(p, &q, "a table name", false)) return NULL;
    t->table = q.name, t->table_off = q.off, t->table_schema = q.schema;
    if (accept_kw(p, "FOR")) {
        if (!accept_kw(p, "EACH") || !accept_kw(p, "ROW")) return syntax_error(p, "EACH ROW");
    }
    p->in_trigger = true;
    if (accept_kw(p, "WHEN") && !(t->when = parse_expr(p, 0))) return NULL;
    if (!accept_kw(p, "BEGIN")) return syntax_error(p, "BEGIN");
    VEC(Stmt *) body = {0};
    while (!failed(p) && !tok_is_kw(&p->tok, "END")) {
        Stmt *st = step(p);
        if (!st) break;
        vec_push(&body, st);
    }
    if (!failed(p) && !body.len) syntax_error(p, "INSERT, UPDATE, DELETE or SELECT");
    t->nbody = (int)body.len;
    t->body = arena_alloc(p->a, sizeof *t->body * (body.len + 1));
    for (size_t i = 0; i < body.len; i++) t->body[i] = body.items[i];
    vec_free(&body);
    if (failed(p)) return NULL;
    t->end_off = p->tok.off + p->tok.n;
    advance(p); /* END */
    p->in_trigger = false;
    return t;
}

TriggerDef *parse_drop_trigger(Parser *p) {
    TriggerDef *t = arena_alloc(p->a, sizeof *t);
    if (accept_kw(p, "IF")) {
        if (!accept_kw(p, "EXISTS")) return syntax_error(p, "EXISTS");
        t->if_exists = true;
    }
    return trigger_name(p, t, false) ? t : NULL;
}
