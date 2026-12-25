/* Foreign keys: is there such a row, and what to say if not (fkey_int.h). */
#include "fkey_int.h"

#include <string.h>

#include "colindex.h"
#include "store.h"
#include "trigger.h"

/* ---- is there such a row? ---- */

static int type_class(int aff) { return aff == AFF_TEXT ? 1 : aff == AFF_NONE ? 0 : 2; }

Match fk_match_of(const Column *parent, const Column *child, Value key) {
    const int p = type_class(parent->aff);
    if (p == type_class(child->aff)) return MATCH_PLAIN;
    if (p == 2) return key.type == VT_INT || key.type == VT_REAL ? MATCH_NUMBER : MATCH_PLAIN;
    return p == 1 ? MATCH_TEXT : MATCH_AS_IS;
}

bool fk_is_plain(const Table *parent, const Table *child, const ForeignKey *f, const int *cols) {
    bool plain = true;
    for (int i = 0; i < f->n; i++) {
        const Column *p = &parent->cols[cols[i]], *c = &child->cols[f->cols[i]];
        plain &= type_class(p->aff) == type_class(c->aff) && p->coll == c->coll;
    }
    return plain;
}

/* A query of one table: names[i] = vals[i] as hows[i] says, under the
 * collation colls[i]. */
static bool row_found(RowSink *k, const Value *vals) {
    (void)vals;
    *(bool *)k->ud = true;
    return true;
}

static bool row_begin(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static bool find_row(Db *db, const char *table, const char *const *names, const Value *vals, const int *colls, const Match *hows, int n, bool *yes, DbError *err) {
    Nest nest;
    nest_begin(db, &nest, false);
    Arena *a = &db->stmt_arena;
    Expr *where = NULL;
    for (int i = 0; i < n; i++) {
        Expr *e = arena_alloc(a, sizeof *e * 5);
        e[0] = (Expr){.kind = EX_LITERAL, .lit = vals[i], .bound = true, .of_row = true, .coll = colls[i]};
        e[1] = (Expr){.kind = EX_CAST, .a = &e[0], .cast_aff = AFF_NUMERIC};
        e[2] = (Expr){.kind = EX_COLUMN, .name = names[i]};
        e[4] = hows[i] == MATCH_TEXT ? (Expr){.kind = EX_CAST, .a = &e[2], .cast_aff = AFF_TEXT} : (Expr){.kind = EX_UNARY, .op = OP_POS, .a = &e[2]};
        e[3] = (Expr){.kind = EX_BINARY, .op = OP_EQ, .a = &e[hows[i] == MATCH_NUMBER ? 1 : 0], .b = &e[hows[i] >= MATCH_TEXT ? 4 : 2]};
        Expr *both = arena_alloc(a, sizeof *both);
        *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = where, .b = &e[3]};
        where = where ? both : &e[3];
    }
    Expr *one = arena_alloc(a, sizeof *one);
    *one = (Expr){.kind = EX_LITERAL, .lit = v_int(1)};
    ResultCol col = {one, NULL, "1"};
    FromItem from = {.name = arena_strndup(a, table, strlen(table))};
    Select q = {.cols = &col, .ncols = 1, .from = &from, .nfrom = 1, .where = where, .limit = one};
    *yes = false;
    RowSink sink = {.begin = row_begin, .row = row_found, .ud = yes, .err = err};
    const bool ok = run_select(db, &q, &sink, err, NULL);
    nest_end(db, &nest);
    return ok;
}

bool fk_has_parent(Db *db, const Table *parent, const ForeignKey *f, const int *cols, const Value *vals, bool many, bool *yes, DbError *err) {
    Arena *a = &db->stmt_arena;
    if (table_cold(parent) || parent->origin) { /* (a stand-in: the table as it is before the statement) */
        const char **names = arena_alloc(a, sizeof *names * (size_t)f->n);
        int *colls = arena_alloc(a, sizeof *colls * (size_t)f->n);
        Match *hows = arena_alloc(a, sizeof *hows * (size_t)f->n);
        Value *v = arena_alloc(a, sizeof *v * (size_t)f->n);
        for (int i = 0; i < f->n; i++) {
            const Column *c = &parent->cols[cols[i]];
            names[i] = c->name, colls[i] = c->coll, hows[i] = MATCH_PLAIN;
            v[i] = apply_affinity(a, vals[i], c->aff);
        }
        return find_row(db, parent->name, names, v, colls, hows, f->n, yes, err);
    }
    Table *p = db_table(db, parent->name);
    if (!p) return db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot read table %s", parent->name);
    if (f->n == 1 && cols[0] == p->ipk) {
        const Value v = apply_affinity(a, vals[0], AFF_INTEGER);
        *yes = v.type == VT_INT && row_with_rowid(p, v.u.i) != NULL;
        return true;
    }
    const TableKey *key = fk_find_key(p, cols, f->n);
    Value *row = arena_alloc(a, sizeof *row * (size_t)(p->ncols + 1));
    for (int i = 0; i < f->n; i++) row[cols[i]] = apply_affinity(a, vals[i], p->cols[cols[i]].aff);
    *yes = key && row_with_key(p, key, row, many) != NULL;
    return true;
}


bool fk_has_child(Db *db, const Table *child, const ForeignKey *f, const Table *parent, const int *cols, const Value *vals, bool *yes, DbError *err) {
    Table *in = f->n == 1 && parent && !child->cols[f->cols[0]].coll && fk_is_plain(parent, child, f, cols) && !table_cold(child)
                    ? db_table(db, child->name) : NULL;
    const uint32_t *pos;
    size_t n;
    if (in && in->rows.len <= 64) {
        *yes = false;
        for (size_t r = 0; r < in->rows.len && !*yes; r++) *yes = in->rows.items[r]->vals[f->cols[0]].type != VT_NULL && !value_compare(in->rows.items[r]->vals[f->cols[0]], vals[0]);
        return true;
    }
    if (in && colidx_equal(in, f->cols[0], vals[0], &db->stmt_arena, &pos, &n)) {
        *yes = n > 0;
        return true;
    }
    Arena *a = &db->stmt_arena;
    const char **names = arena_alloc(a, sizeof *names * (size_t)f->n);
    int *colls = arena_alloc(a, sizeof *colls * (size_t)f->n);
    Match *hows = arena_alloc(a, sizeof *hows * (size_t)f->n);
    for (int i = 0; i < f->n; i++) {
        const Column *c = &child->cols[f->cols[i]], *p = parent ? &parent->cols[cols[i]] : c;
        names[i] = c->name, colls[i] = p->coll;
        hows[i] = fk_match_of(p, c, vals[i]);
    }
    return find_row(db, child->name, names, vals, colls, hows, f->n, yes, err);
}

/* "pid = 7" of a key, for hints. */
static void key_text(StrBuf *sb, const Table *t, const int *cols, const Value *vals, int n) {
    for (int i = 0; i < n; i++) {
        if (i) sb_puts(sb, ", ");
        sb_printf(sb, "%s = ", t->cols[cols[i]].name);
        if (vals[i].type == VT_TEXT) sb_printf(sb, "'%.*s'", vals[i].n > 60 ? 60 : (int)vals[i].n, vals[i].u.s);
        else value_to_json(sb, vals[i]);
    }
}

bool fk_failed_key(Db *db, const Table *child, const ForeignKey *f, const Value *vals, DbError *err) {
    *err = (DbError){0};
    db_error(err, "check_violation", ERR_AT_STATEMENT, "FOREIGN KEY constraint failed");
    db->failed = OC_ABORT;
    StrBuf sb = {0};
    key_text(&sb, child, f->cols, vals, f->n);
    sb_printf(&sb, ", but %s has no such row", f->parent);
    for (int i = 0; f->to && i < f->n; i++) sb_printf(&sb, "%s%s", i ? ", " : f->n > 1 ? " by its columns " : " by its column ", f->to[i]);
    db_error_hint(err, "a row of %s would have %s: insert that first, or delete or change the row of %s", child->name, sb_cstr(&sb), child->name);
    sb_free(&sb);
    return false;
}

bool fk_failed_parent(Db *db, const Table *parent, const FkRef *r, const Value *vals, bool restricts, DbError *err) {
    *err = (DbError){0};
    db_error(err, "check_violation", ERR_AT_STATEMENT, "FOREIGN KEY constraint failed");
    db->failed = OC_ABORT;
    StrBuf sb = {0};
    key_text(&sb, parent, r->cols, vals, ref_key(r)->n);
    db_error_hint(err, "rows of %s refer to the row of %s with %s%s: delete or change them first", r->child->name, parent->name, sb_cstr(&sb), restricts ? " (RESTRICT)" : "");
    sb_free(&sb);
    return false;
}
