/* Foreign keys as defined: from CREATE TABLE, through ALTER TABLE, back to
 * text (fkey.h). */
#include "fkey_int.h"

#include "store.h"

#include <stdlib.h>
#include <string.h>

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }
static char *copy_of(const char *s) { return xstrndup(s, strlen(s)); }

bool fk_define(Table *t, const CreateTable *c, DbError *err) {
    for (int i = 0; i < c->nfks; i++) {
        const FkDef *d = &c->fks[i];
        if (d->of_column && d->nto > 1) {
            return db_error(err, "syntax_error", d->parent_off, "foreign key on %s should reference only one column of table %s", d->cols[0], d->parent);
        }
        if (d->to && d->nto != d->n) {
            db_error(err, "syntax_error", d->parent_off, "number of columns in foreign key does not match the number of columns in the referenced table");
            db_error_hint(err, "expected %d column%s after REFERENCES %s, found %d", d->n, d->n == 1 ? "" : "s", d->parent, d->nto);
            return false;
        }
        ForeignKey f = {.cols = xmalloc(sizeof *f.cols * (size_t)d->n), .n = d->n, .on_delete = d->on_delete, .on_update = d->on_update,
                        .deferred = d->deferred, .of_column = d->of_column};
        for (int k = 0; k < d->n; k++) {
            f.cols[k] = table_find_column(t, d->cols[k]);
            if (f.cols[k] >= 0) continue;
            free(f.cols);
            db_error(err, "no_such_column", d->offs[k], "unknown column \"%s\" in foreign key definition", d->cols[k]);
            column_list_hint(err, t, d->cols[k]);
            return false;
        }
        f.parent = copy_of(d->parent);
        if (d->to) {
            f.to = xmalloc(sizeof *f.to * (size_t)d->n);
            for (int k = 0; k < d->n; k++) f.to[k] = copy_of(d->to[k]);
        }
        vec_push(&t->fkeys, f);
    }
    return true;
}

/* A UNIQUE key counts if it compares as the columns do. */
static bool key_of(const Table *parent, const TableKey *key, const int *cols, int n) {
    if (key->n != n) return false;
    for (int j = 0; j < n; j++) {
        if (key_coll(parent, key, j) != parent->cols[key->cols[j]].coll) return false;
    }
    int hits = 0;
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) hits += key->cols[j] == cols[i];
    }
    return hits == n;
}

const TableKey *fk_find_key(const Table *parent, const int *cols, int n) {
    if (n == 1 && cols[0] == parent->ipk) return NULL;
    const TableKey *key = NULL;
    for (size_t k = 0; k < parent->keys.len && !key; k++) {
        const TableKey *x = &parent->keys.items[k];
        if (key_of(parent, x, cols, n) || (x->primary && x->n == n && memcmp(x->cols, cols, sizeof *cols * (size_t)n) == 0)) key = x;
    }
    return key;
}

int *fk_parent_key(const Table *parent, const ForeignKey *f) {
    int *cols = xmalloc(sizeof *cols * (size_t)(f->n + 1));
    bool ok = !parent->view_sql && !parent->fts;
    if (!f->to) {
        const TableKey *primary = NULL;
        for (size_t k = 0; k < parent->keys.len; k++) {
            if (parent->keys.items[k].primary) primary = &parent->keys.items[k];
        }
        if (parent->ipk >= 0) cols[0] = parent->ipk, ok = ok && f->n == 1;
        else if (primary && primary->n == f->n) memcpy(cols, primary->cols, sizeof *cols * (size_t)f->n);
        else ok = false;
    } else {
        for (int i = 0; i < f->n && ok; i++) ok = (cols[i] = table_find_column(parent, f->to[i])) >= 0;
        ok = ok && ((f->n == 1 && cols[0] == parent->ipk) || fk_find_key(parent, cols, f->n));
    }
    if (ok) return cols;
    free(cols);
    return NULL;
}

bool fk_mismatch(const char *child, const ForeignKey *f, uint32_t off, DbError *err) {
    db_error(err, "syntax_error", off, "foreign key mismatch - \"%s\" referencing \"%s\"", child, f->parent);
    db_error_hint(err, "expected columns of %s that are its PRIMARY KEY or UNIQUE: correct REFERENCES in %s, or CREATE UNIQUE INDEX on them", f->parent, child);
    return false;
}

void fk_rename(Db *db, const Table *t, const char *from, const char *to) {
    VEC(char *) names = {0}; /* (table_for_write changes the catalog) */
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const Table *c = e->value;
        bool hit = false;
        for (size_t i = 0; i < c->fkeys.len; i++) hit |= same(c->fkeys.items[i].parent, t->name);
        if (hit) vec_push(&names, copy_of(c->name));
    }
    char *parent = copy_of(t->name);
    for (size_t x = 0; x < names.len; x++) {
        Table *c = catalog_find(&db->catalog, names.items[x]);
        if (c) c = table_for_def(db, c);
        for (size_t i = 0; c && i < c->fkeys.len; i++) {
            ForeignKey *f = &c->fkeys.items[i];
            if (!same(f->parent, parent)) continue;
            char **at = from ? NULL : &f->parent;
            for (int k = 0; from && f->to && k < f->n; k++) {
                if (same(f->to[k], from)) at = &f->to[k];
            }
            if (!at) continue;
            free(*at);
            *at = copy_of(to);
        }
        free(names.items[x]);
    }
    vec_free(&names);
    free(parent);
}

bool fk_drop_column_ok(const Table *t, int col, uint32_t off, DbError *err) {
    for (size_t i = 0; i < t->fkeys.len; i++) {
        const ForeignKey *f = &t->fkeys.items[i];
        for (int k = 0; k < f->n && !f->of_column; k++) {
            if (f->cols[k] != col) continue;
            return db_error(err, "syntax_error", off, "error in table %s after drop column: unknown column \"%s\" in foreign key definition", t->name,
                            t->cols[col].name);
        }
    }
    return true;
}

void fk_column_gone(Table *t, int col) {
    size_t keep = 0;
    for (size_t i = 0; i < t->fkeys.len; i++) {
        ForeignKey f = t->fkeys.items[i];
        if (f.of_column && f.cols[0] == col) { /* (its own REFERENCES goes with it) */
            fkey_clear(&f);
            continue;
        }
        for (int k = 0; k < f.n; k++) f.cols[k] -= f.cols[k] > col;
        t->fkeys.items[keep++] = f;
    }
    t->fkeys.len = keep;
}

const char *fk_action_name(int action) {
    static const char *const names[] = {"NO ACTION", "RESTRICT", "SET NULL", "SET DEFAULT", "CASCADE"};
    return names[action];
}

void fk_sql(StrBuf *sb, const ForeignKey *f) {
    sb_puts(sb, " REFERENCES ");
    sb_name(sb, f->parent);
    for (int i = 0; f->to && i < f->n; i++) sb_puts(sb, i ? ", " : " ("), sb_name(sb, f->to[i]);
    if (f->to) sb_putc(sb, ')');
    if (f->on_delete) sb_printf(sb, " ON DELETE %s", fk_action_name(f->on_delete));
    if (f->on_update) sb_printf(sb, " ON UPDATE %s", fk_action_name(f->on_update));
    if (f->deferred) sb_puts(sb, " DEFERRABLE INITIALLY DEFERRED");
}

static Value text(const char *s) { return v_text(s, (uint32_t)strlen(s)); }

bool fk_list_rows(Db *db, const char *table, void (*emit)(void *, const Value *), void *ud) {
    const Table *t = table ? catalog_find(&db->catalog, table) : NULL;
    for (size_t i = t ? t->fkeys.len : 0; i-- > 0;) { /* (the last one written is number 0) */
        const ForeignKey *f = &t->fkeys.items[i];
        for (int k = 0; k < f->n; k++) {
            const Value row[8] = {v_int((int64_t)(t->fkeys.len - 1 - i)), v_int(k), text(f->parent), text(t->cols[f->cols[k]].name),
                                  f->to ? text(f->to[k]) : v_null(), text(fk_action_name(f->on_update)), text(fk_action_name(f->on_delete)), text("NONE")};
            emit(ud, row);
        }
    }
    return true;
}

static bool check_table(Db *db, const char *name, void (*emit)(void *, const Value *), void *ud, DbError *err) {
    const Table *t = catalog_find(&db->catalog, name);
    if (!t) {
        db_error(err, "no_such_table", ERR_AT_STATEMENT, "no such table: %s", name);
        table_list_hint(db, err, name);
        return false;
    }
    if (!t->fkeys.len) return true;
    t = db_table(db, name);
    if (!t) return db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot read table %s", name);
    const size_t n = t->fkeys.len;
    const Table **parents = arena_alloc(&db->stmt_arena, sizeof *parents * n);
    int **cols = xcalloc(n, sizeof *cols), widest = 1;
    bool ok = true;
    for (size_t i = 0; i < n && ok; i++) {
        const ForeignKey *f = &t->fkeys.items[i];
        parents[i] = catalog_find(&db->catalog, f->parent) ? db_table(db, f->parent) : NULL;
        cols[i] = parents[i] ? fk_parent_key(parents[i], f) : NULL;
        if (parents[i] && !cols[i]) ok = fk_mismatch(name, f, ERR_AT_STATEMENT, err);
        if (f->n > widest) widest = f->n;
    }
    Value *v = arena_alloc(&db->stmt_arena, sizeof *v * (size_t)widest);
    for (size_t r = 0; r < t->rows.len && ok; r++) {
        const Row *row = t->rows.items[r];
        for (size_t i = n; i-- > 0 && ok;) { /* (number 0 is the last one) */
            const ForeignKey *f = &t->fkeys.items[i];
            bool yes = false;
            if (!fk_key_from(t, row->vals, row->rowid, f->cols, f->n, v)) continue;
            if (parents[i]) ok = fk_has_parent(db, parents[i], f, cols[i], v, true, &yes, err);
            if (!ok || yes) continue;
            const Value out[4] = {v_text(t->name, (uint32_t)strlen(t->name)), v_int(row->rowid), v_text(f->parent, (uint32_t)strlen(f->parent)),
                                  v_int((int64_t)(n - 1 - i))};
            emit(ud, out);
        }
    }
    for (size_t i = 0; i < n; i++) free(cols[i]);
    free(cols);
    return ok;
}

static int by_seq(const void *a, const void *b) {
    const Table *x = *(Table *const *)a, *y = *(Table *const *)b;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

bool fk_check_rows(Db *db, const char *table, void (*emit)(void *, const Value *), void *ud, DbError *err) {
    if (table) return check_table(db, table, emit, ud, err);
    VEC(Table *) ts = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        if (((Table *)e->value)->fkeys.len) vec_push(&ts, e->value);
    }
    if (ts.len > 1) qsort(ts.items, ts.len, sizeof *ts.items, by_seq);
    bool ok = true;
    for (size_t i = 0; i < ts.len && ok; i++) ok = check_table(db, ts.items[i]->name, emit, ud, err);
    vec_free(&ts);
    return ok;
}
