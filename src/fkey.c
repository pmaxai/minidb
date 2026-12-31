/* Foreign keys enforced: see fkey.h. */
#include "fkey_int.h"

#include <stdlib.h>
#include <string.h>

#include "codec.h"
#include "store.h"
#include "temp.h"


static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

bool fk_on(const Db *db) { return db->fk && db->fk->on; }
bool fk_deferring(const Db *db) { return db->fk && db->fk->defer; }
bool fk_noting(const Db *db) { return fk_on(db) && db->fk->noting > 0; }

static struct FkState *state(Db *db) {
    if (!db->fk) {
        db->fk = xcalloc(1, sizeof *db->fk);
        hm_init(&db->fk->now, false);
        hm_init(&db->fk->later, false);
        hm_init(&db->fk->soon, false);
    }
    return db->fk;
}

void fk_set(Db *db, bool on) {
    if (on || db->fk) state(db)->on = on;
}

void fk_defer(Db *db, bool on) {
    if (on || db->fk) state(db)->defer = on;
}

void fk_refs_clear(struct FkState *s) {
    for (size_t i = 0; i < s->refs.len; i++) free(s->refs.items[i].cols);
    s->refs.len = 0;
    s->of = NULL;
}

static void keys_clear(HashMap *m) {
    size_t it = 0;
    const HmEntry *e;
    if (!m->len) return;
    while (hm_next(m, &it, &e)) {
        free(((FkKey *)e->value)->child);
        free(e->value);
    }
    hm_free(m);
    hm_init(m, false);
}

/* The statement is over, ok or not: what it put off counts, or does not. */
static void soon_over(struct FkState *s, bool ok) {
    if (!s->soon.len) return;
    size_t it = 0;
    const HmEntry *e;
    while (ok && hm_next(&s->soon, &it, &e)) {
        FkKey *k = hm_put(&s->later, e->key, e->keylen, e->value); /* (one that was there goes) */
        if (k) free(k->child), free(k);
    }
    if (ok) hm_free(&s->soon), hm_init(&s->soon, false);
    else keys_clear(&s->soon);
}

/* A statement is over. */
static void forget(struct FkState *s) {
    for (size_t i = 0; i < s->moves.len; i++) fk_moves_free(&s->moves.items[i]);
    s->moves.len = 0;
    keys_clear(&s->now);
    fk_refs_clear(s);
    s->bad = (DbError){0};
}

void fk_transaction_end(Db *db) {
    if (!db->fk) return;
    keys_clear(&db->fk->later);
    db->fk->defer = false;
}

void fk_free(Db *db) {
    struct FkState *s = db->fk;
    if (!s) return;
    forget(s);
    fk_transaction_end(db);
    vec_free(&s->moves);
    vec_free(&s->refs);
    hm_free(&s->now);
    hm_free(&s->later);
    keys_clear(&s->soon);
    hm_free(&s->soon);
    free(s->key);
    free(s);
    db->fk = NULL;
}

static Value *room(struct FkState *s, int n) {
    if (n > s->nkey) s->key = xrealloc(s->key, sizeof *s->key * (size_t)(s->nkey = n + 8));
    return s->key;
}

/* ---- who refers to whom ---- */

static int newest_first(const void *a, const void *b) {
    const FkRef *x = a, *y = b;
    if (x->child->seq != y->child->seq) return x->child->seq < y->child->seq ? 1 : -1;
    return y->fk - x->fk;
}

/* s->refs: the foreign keys of all tables that mean t, the newest first
 * (SQLite's order: their actions run in it). */
static void find_refs(Db *db, const Table *t) {
    struct FkState *s = db->fk;
    if (s->of == t) return;
    fk_refs_clear(s);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const Table *c = e->value;
        for (size_t i = 0; i < c->fkeys.len; i++) {
            const ForeignKey *f = &c->fkeys.items[i];
            if (!same(f->parent, t->name)) continue;
            int *cols = fk_parent_key(t, f);
            vec_push(&s->refs, ((FkRef){c, (int)i, cols, cols && fk_is_plain(t, c, f, cols), 0}));
        }
    }
    if (s->refs.len > 1) qsort(s->refs.items, s->refs.len, sizeof *s->refs.items, newest_first);
    s->of = t;
}

size_t fk_count_refs(Db *db, const Table *t) {
    fk_refs_clear(db->fk); /* (t may be another table at an old one's place) */
    find_refs(db, t);
    return db->fk->refs.len;
}

bool fk_matters(Db *db, const Table *t) { return fk_on(db) && t && (t->fkeys.len || fk_count_refs(db, t)); }

bool fk_reads_itself(Db *db, const Table *t) {
    if (!fk_on(db)) return false;
    for (size_t i = 0; i < t->fkeys.len; i++) {
        if (same(t->fkeys.items[i].parent, t->name)) return true;
    }
    return false;
}

/* What the statement changes: per column (the last: the rowid). NULL: all.
 * False: it names a column that is not there (as it will find out). */
static bool columns_set(Db *db, const Table *t, const Update *u, const bool **out) {
    *out = NULL;
    if (!u) return true;
    bool *set = arena_alloc(&db->stmt_arena, (size_t)t->ncols + 1);
    for (int i = 0; i < u->n; i++) {
        const int c = table_find_column(t, u->cols[i]);
        if (c >= 0) set[c] = true;
        else if (names_rowid(t, u->cols[i])) set[t->ipk >= 0 ? t->ipk : t->ncols] = true;
        else return false;
    }
    for (int c = 0; c < t->ncols; c++) set[c] |= t->cols[c].gen_sql != NULL; /* (it may read one of them) */
    *out = set;
    return true;
}

static bool any_set(const bool *set, const int *cols, int n) {
    for (int i = 0; set && i < n; i++) {
        if (set[cols[i]]) return true;
    }
    return !set;
}

/* Does the statement set (NULL: all) a column that r names, whose parent has no such key? */
static bool names_set(const Table *t, const FkRef *r, const bool *set) {
    const ForeignKey *f = ref_key(r);
    for (int i = 0; set && f->to && i < f->n; i++) {
        const int c = table_find_column(t, f->to[i]);
        if (c >= 0 && set[c]) return true;
    }
    for (size_t k = 0; set && !f->to && k < t->keys.len; k++) {
        if (t->keys.items[k].primary && any_set(set, t->keys.items[k].cols, t->keys.items[k].n)) return true;
    }
    return !set || (!f->to && t->ipk >= 0 && set[t->ipk]);
}

/* Does the statement touch a key at all? Then, as in SQLite, all foreign
 * keys of a table that refers to itself are looked at. Needs find_refs. */
static bool touches(const struct FkState *s, const Table *t, const bool *set) {
    bool yes = !set;
    for (size_t i = 0; i < t->fkeys.len && !yes; i++) yes = any_set(set, t->fkeys.items[i].cols, t->fkeys.items[i].n);
    for (size_t i = 0; i < s->refs.len && !yes; i++) yes = s->refs.items[i].cols ? any_set(set, s->refs.items[i].cols, ref_key(&s->refs.items[i])->n) : names_set(t, &s->refs.items[i], set);
    return yes;
}

/* Is foreign key f of t to be looked at? */
static bool concerns(const Table *t, const ForeignKey *f, const bool *set, bool touched) {
    return any_set(set, f->cols, f->n) || (touched && same(f->parent, t->name));
}

int fk_action_of(const struct FkState *s, const ForeignKey *f, bool update) {
    const int a = update ? f->on_update : f->on_delete;
    return a == FK_RESTRICT && s->defer ? FK_NO_ACTION : a;
}

/* The foreign keys of t that the statement touches can be checked. */
static bool own_ok(Db *db, const Table *t, const bool *set, uint32_t off, bool *any, DbError *err) {
    const bool touched = touches(db->fk, t, set);
    for (size_t i = t->fkeys.len; i-- > 0;) { /* (SQLite's order) */
        const ForeignKey *f = &t->fkeys.items[i];
        if (!concerns(t, f, set, touched)) continue;
        *any = true;
        const Table *parent = catalog_find(&db->catalog, f->parent);
        if (!parent) {
            db_error(err, "no_such_table", off, "no such table: main.%s", f->parent);
            db_error_hint(err, "table %s REFERENCES it: create %s, or PRAGMA foreign_keys = OFF", t->name, f->parent);
            return false;
        }
        int *cols = fk_parent_key(parent, f);
        if (!cols) return fk_mismatch(t->name, f, off, err);
        free(cols);
    }
    return true;
}

/* rowid = 7: one row at most. */
static bool finds_one(const Table *t, const Expr *w) {
    if (!w || w->kind != EX_BINARY || w->op != OP_EQ) return false;
    const Expr *c = w->a->kind == EX_COLUMN ? w->a : w->b, *v = c == w->a ? w->b : w->a;
    return c->kind == EX_COLUMN && v->kind == EX_LITERAL && (names_rowid(t, c->name) || (t->ipk >= 0 && same(t->cols[t->ipk].name, c->name)));
}

/* What an action does to a child: DELETE (set NULL) or UPDATE of these columns. */
typedef struct FkAct {
    const Table *child;
    const bool *set;
} FkAct;

enum { ACT_LEVELS = 16 };

/* The actions of the foreign keys that refer to t when a statement deletes
 * from it (set NULL) or sets these columns, in acts; how many. */
static size_t actions_on(Db *db, const Table *t, const bool *set, FkAct **acts) {
    struct FkState *s = db->fk;
    fk_count_refs(db, t);
    *acts = arena_alloc(&db->stmt_arena, sizeof **acts * (s->refs.len + 1));
    size_t n = 0;
    for (size_t i = 0; i < s->refs.len; i++) {
        const FkRef *r = &s->refs.items[i];
        const ForeignKey *f = ref_key(r);
        const int a = fk_action_of(s, f, set != NULL);
        if (a == FK_NO_ACTION || a == FK_RESTRICT || !r->cols || !any_set(set, r->cols, f->n)) continue;
        bool *of = NULL;
        if (set || a != FK_CASCADE) {
            of = arena_alloc(&db->stmt_arena, (size_t)r->child->ncols + 1);
            for (int j = 0; j < f->n; j++) of[f->cols[j]] = true;
        }
        (*acts)[n++] = (FkAct){r->child, of};
    }
    return n;
}

/* As in SQLite, which prepares the actions' statements with the one that
 * may start them: the foreign keys that they touch can be checked, too,
 * whether a row is found or not. */
static bool actions_ok(Db *db, const Table *t, const bool *set, uint32_t off, int level, DbError *err) {
    FkAct *acts;
    const size_t n = level < ACT_LEVELS ? actions_on(db, t, set, &acts) : 0;
    for (size_t i = 0; i < n; i++) {
        const FkAct *a = &acts[i];
        bool any = false;
        for (int c = 0; a->set && c < a->child->ncols; c++) {
            if (a->set[c] && a->child->cols[c].gen_sql) return generated_write_error(a->child, c, off, err);
        }
        if (a->child == t) continue; /* (its own were looked at) */
        fk_count_refs(db, a->child);
        if (a->child->fkeys.len > 1 && !own_ok(db, a->child, a->set, off, &any, err)) return false;
        const struct FkState *s = db->fk;
        for (size_t k = 0; k < s->refs.len; k++) {
            if (!s->refs.items[k].cols && touches(s, a->child, a->set)) return fk_mismatch(s->refs.items[k].child->name, ref_key(&s->refs.items[k]), off, err);
        }
        if (!actions_ok(db, a->child, a->set, off, level + 1, err)) return false;
    }
    return true;
}

bool fk_parents_ok(Db *db, const Table *t, bool many, uint32_t off, DbError *err) {
    if (!fk_on(db) || t->view_sql || t->fts || db->fk->dropping) return true;
    const struct FkState *s = db->fk;
    fk_count_refs(db, t);
    for (size_t i = 0; i < s->refs.len; i++) {
        const FkRef *r = &s->refs.items[i];
        if (!r->cols && (many || ref_key(r)->deferred || s->defer)) return fk_mismatch(r->child->name, ref_key(r), off, err);
    }
    return true;
}

bool fk_plan(Db *db, const Table *t, StmtKind kind, const Update *u, const Expr *where, OnConflict oc, uint32_t off, FkPlan *plan, DbError *err) {
    *plan = FK_NONE;
    if (!fk_on(db) || !t || t->view_sql || t->fts) return true;
    struct FkState *s = db->fk;
    const bool replaces = kind != ST_DELETE && (oc == OC_REPLACE || (oc == OC_NONE && t->conflicts));
    const bool *set;
    if (!columns_set(db, t, u, &set)) return true;
    bool own = false, refs = false, itself = false, acts = false;
    fk_count_refs(db, t);
    if (t->fkeys.len && !s->dropping && !own_ok(db, t, set, off, &own, err)) return false;
    const bool touched = kind == ST_UPDATE && touches(s, t, set);
    for (size_t i = 0; i < s->refs.len; i++) {
        const FkRef *r = &s->refs.items[i];
        const ForeignKey *f = ref_key(r);
        const bool changes = kind == ST_DELETE || (kind == ST_UPDATE && (r->cols ? any_set(set, r->cols, f->n) : touched)); /* (SQLite then looks for all their keys) */
        if (!changes && !replaces) continue;
        if (!r->cols && s->dropping) continue;
        if (!r->cols) return fk_mismatch(r->child->name, f, off, err);
        refs = true;
        itself |= r->child == t;
        acts |= (changes && fk_action_of(s, f, kind == ST_UPDATE) != FK_NO_ACTION) || (replaces && fk_action_of(s, f, false) != FK_NO_ACTION);
    }
    if (acts) { /* (DROP TABLE, too, forgives only the foreign keys of its own table) */
        const bool ok = actions_ok(db, t, kind == ST_DELETE || replaces ? NULL : set, off, 0, err);
        fk_count_refs(db, t);
        if (!ok) return false;
    }
    if (kind == ST_DELETE) own = false; /* (a child may always go) */
    if (acts) *plan = !replaces && oc != OC_FAIL && kind != ST_INSERT && fk_sets_ok(db, t, kind == ST_UPDATE, finds_one(t, where), s->noting > 0) ? FK_SETS : FK_BY_ROW;
    else if (s->noting) *plan = FK_NONE; /* (fk_row looks at each row) */
    else if (refs && (kind != ST_DELETE || itself)) *plan = FK_AFTER;
    else if (own || refs) *plan = FK_BEFORE;
    return true;
}

bool fk_leaves_cold(Db *db, const Table *t, const Stmt *st, bool *later) {
    *later = false;
    if (!fk_on(db)) return true;
    FkPlan plan;
    DbError err = {0};
    const OnConflict oc = st->kind == ST_INSERT ? st->insert->conflict : st->kind == ST_UPDATE ? (OnConflict)st->update->conflict : OC_NONE;
    const Expr *where = st->kind == ST_UPDATE ? st->update->where : st->kind == ST_DELETE ? st->del->where : NULL;
    if (!fk_plan(db, t, st->kind, st->kind == ST_UPDATE ? st->update : NULL, where, oc, 0, &plan, &err)) return false;
    *later = plan > FK_BEFORE;
    return plan <= FK_BEFORE || (plan <= FK_SETS && st->kind != ST_INSERT);
}

void fk_tables_changed(Db *db) {
    if (db->fk) fk_refs_clear(db->fk);
}

/* ---- notes ---- */

static size_t bytes_of(Value v) { return v.type == VT_TEXT || v.type == VT_BLOB ? v.n : v.type == VT_VECTOR ? sizeof(float) * v.n : 0; }

static void note(HashMap *m, const char *child, int fk, const Value *vals, int n) {
    StrBuf code = {0};
    sb_puts(&code, child);
    sb_putc(&code, 0);
    enc_u32(&code, (uint32_t)fk);
    size_t extra = 0;
    for (int i = 0; i < n; i++) {
        enc_value(&code, vals[i]);
        extra += bytes_of(vals[i]) + sizeof(float);
    }
    if (!hm_get(m, code.buf, code.len, NULL)) {
        FkKey *k = xmalloc(sizeof *k + sizeof(Value) * (size_t)n + extra);
        k->child = xstrndup(child, strlen(child));
        k->fk = fk;
        k->n = n;
        char *at = (char *)(k->vals + n);
        for (int i = 0; i < n; i++) {
            k->vals[i] = vals[i];
            const size_t b = bytes_of(vals[i]);
            if (!b) continue;
            memcpy(at, vals[i].type == VT_VECTOR ? (const char *)vals[i].u.v : vals[i].u.s, b);
            if (vals[i].type == VT_VECTOR) k->vals[i].u.v = (const float *)(const void *)at;
            else k->vals[i].u.s = at;
            at += (b + sizeof(float) - 1) / sizeof(float) * sizeof(float);
        }
        hm_put(m, code.buf, code.len, k);
    }
    sb_free(&code);
}

/* Is the check of f put off until COMMIT, now? */
static bool put_off(const Db *db, const ForeignKey *f) {
    const struct FkState *s = db->fk;
    const bool alone = s->noting ? s->alone : !db->in_txn || db->implicit_txn;
    return !alone && (f->deferred || s->defer);
}

void fk_row(Db *db, const Table *t, Row *old, Row *now, const bool *changed) {
    struct FkState *s = db->fk;
    find_refs(db, t);
    const bool touched = t->fkeys.len && touches(s, t, changed);
    for (size_t i = 0; now && i < t->fkeys.len; i++) {
        const ForeignKey *f = &t->fkeys.items[i];
        Value *v = room(s, f->n);
        if (!concerns(t, f, changed, touched) || !fk_key_from(t, now->vals, now->rowid, f->cols, f->n, v)) continue;
        note(put_off(db, f) ? &s->soon : &s->now, t->name, (int)i, v, f->n);
    }
    if (!old) return;
    for (size_t i = 0; i < s->refs.len; i++) {
        FkRef *r = &s->refs.items[i];
        const ForeignKey *f = ref_key(r);
        if (!r->cols) {
            if (!s->bad.set && !s->dropping && (!now || touches(s, t, changed))) fk_mismatch(r->child->name, f, ERR_AT_STATEMENT, &s->bad);
            continue;
        }
        Value *v = room(s, f->n);
        if (now && !any_set(changed, r->cols, f->n)) continue;
        if (!fk_key_from(t, old->vals, old->rowid, r->cols, f->n, v)) continue;
        bool stays = now != NULL; /* (as its columns compare) */
        for (int k = 0; stays && k < f->n; k++) {
            const Value x = fk_value_at(t, now->vals, now->rowid, r->cols[k]);
            stays = value_compare_coll(v[k], x, t->cols[r->cols[k]].coll) == 0;
        }
        if (stays) continue;
        const int action = fk_action_of(s, f, now != NULL);
        /* (CASCADE and SET NULL leave no row with that key) */
        if (!r->plain || has_triggers(db, r->child) || (action != FK_CASCADE && action != FK_SET_NULL)) note(put_off(db, f) ? &s->soon : &s->now, r->child->name, r->fk, v, f->n);
        if (action == FK_NO_ACTION) continue;
        /* (UPDATE OR REPLACE deletes rows, too: what these ask for is done before) */
        if (!r->moves || s->moves.items[r->moves - 1].update != (now != NULL)) {
            vec_push(&s->moves, ((FkMoves){xstrndup(t->name, strlen(t->name)), xstrndup(r->child->name, strlen(r->child->name)), r->fk, now != NULL, {0}, {0}}));
            r->moves = s->moves.len;
        }
        FkMoves *m = &s->moves.items[r->moves - 1];
        row_ref(old);
        vec_push(&m->old, old);
        if (!now) continue;
        row_ref(now);
        vec_push(&m->now, now);
    }
}

/* ---- FK_BEFORE ---- */

/* The parents' keys of the new rows themselves (a table that refers to
 * itself), as distinct_key writes them under the columns' collations. */
static void fold_key(Arena *a, const Table *t, const int *cols, Value *v, int n, StrBuf *code) {
    for (int k = 0; k < n; k++) v[k] = value_coll_key(a, apply_affinity(a, v[k], t->cols[cols[k]].aff), t->cols[cols[k]].coll);
    distinct_key(code, v, n);
}

typedef struct NewKeys {
    bool made, mapped; /* (has is there) */
    bool ascending;    /* the new rowids */
    HashMap has;
} NewKeys;

static bool among_new(Db *db, NewKeys *nk, const Table *t, const ForeignKey *f, const int *cols, Value *key, Value *const *rows, const int64_t *rowids,
                      const bool *skip, size_t n) {
    Arena *a = &db->stmt_arena;
    if (f->n == 1 && cols[0] == t->ipk) { /* (rowids mostly ascend) */
        const Value v = apply_affinity(a, key[0], AFF_INTEGER);
        if (v.type != VT_INT) return false;
        if (!nk->made) {
            nk->made = nk->ascending = true;
            for (size_t r = 1; r < n && nk->ascending; r++) nk->ascending = rowids[r - 1] < rowids[r];
        }
        size_t lo = 0, hi = n;
        while (lo < hi && nk->ascending) {
            const size_t mid = lo + (hi - lo) / 2;
            if (rowids[mid] < v.u.i) lo = mid + 1;
            else hi = mid;
        }
        if (nk->ascending) return lo < n && rowids[lo] == v.u.i && !skip[lo];
        nk->made = nk->mapped;
    }
    StrBuf code = {0};
    if (!nk->made) {
        nk->made = nk->mapped = true;
        hm_init(&nk->has, false);
        Value *v = arena_alloc(a, sizeof *v * (size_t)f->n);
        for (size_t r = 0; r < n; r++) {
            if (skip[r] || !fk_key_from(t, rows[r], rowids[r], cols, f->n, v)) continue;
            fold_key(a, t, cols, v, f->n, &code);
            hm_put(&nk->has, code.buf, code.len, NULL);
        }
    }
    fold_key(a, t, cols, key, f->n, &code);
    const bool yes = hm_get(&nk->has, code.buf, code.len, NULL);
    sb_free(&code);
    return yes;
}

typedef struct NewRows {
    Value *const *rows;
    const int64_t *rowids;
    const bool *skip, *changed;
    size_t n;
} NewRows;

/* The new rows' parents by foreign key i of t. */
static bool parents_ok(Db *db, const Table *t, size_t i, const Table *parent, const int *cols, const NewRows *b, DbError *err) {
    const ForeignKey *f = &t->fkeys.items[i];
    NewKeys nk = {0};
    const Value *last = NULL; /* (rows often come by parent) */
    Value *v = arena_alloc(&db->stmt_arena, sizeof *v * 2 * (size_t)f->n), *w = v + f->n;
    bool ok = true;
    for (size_t r = 0; r < b->n && ok; r++) {
        if (b->skip[r] || !fk_key_from(t, b->rows[r], b->rowids[r], f->cols, f->n, v)) continue;
        bool again = last != NULL;
        for (int k = 0; again && k < f->n; k++) again = v[k].type == w[k].type && value_compare(v[k], w[k]) == 0;
        if (again) continue;
        bool yes = false;
        ok = fk_has_parent(db, parent, f, cols, v, b->n > 1, &yes, err);
        if (!ok) break;
        memcpy(w, v, sizeof *v * (size_t)f->n);
        last = w;
        if (yes || (parent == t && !b->changed && among_new(db, &nk, t, f, cols, v, b->rows, b->rowids, b->skip, b->n))) continue;
        if (put_off(db, f)) note(&db->fk->later, t->name, (int)i, w, f->n);
        else ok = fk_failed_key(db, t, f, w, err);
    }
    if (nk.mapped) hm_free(&nk.has);
    return ok;
}

bool fk_rows_ok(Db *db, const Table *t, Value *const *rows, const int64_t *rowids, const bool *skip, size_t n, const bool *changed, bool *late, DbError *err) {
    if (!t->fkeys.len || !fk_on(db) || db->fk->noting) return true;
    const NewRows b = {rows, rowids, skip, changed, n};
    fk_count_refs(db, t);
    const bool touched = touches(db->fk, t, changed);
    for (int pass = 0; pass < 2; pass++) { /* (those that SQLite looks at at the end come last) */
        *late = pass == 1;
        for (size_t i = 0; i < t->fkeys.len; i++) {
            const ForeignKey *f = &t->fkeys.items[i];
            if (f->deferred != (pass == 1) || !concerns(t, f, changed, touched)) continue;
            const Table *parent = catalog_find(&db->catalog, f->parent);
            int *cols = parent ? fk_parent_key(parent, f) : NULL;
            const bool ok = !cols || parents_ok(db, t, i, parent, cols, &b, err); /* (fk_plan has seen those without) */
            free(cols);
            if (!ok) return false;
        }
    }
    return true;
}

bool fk_deletes_ok(Db *db, const Table *t, const size_t *pos, size_t n, DbError *err) {
    if (!fk_on(db) || db->fk->noting || !fk_count_refs(db, t)) return true;
    struct FkState *s = db->fk;
    __typeof__(s->refs) refs = s->refs; /* (the queries ask, too) */
    memset(&s->refs, 0, sizeof s->refs);
    s->of = NULL;
    bool ok = true;
    for (size_t i = 0; i < refs.len && ok; i++) {
        const FkRef *r = &refs.items[i];
        const ForeignKey *f = ref_key(r);
        Value *v = arena_alloc(&db->stmt_arena, sizeof *v * (size_t)f->n);
        for (size_t x = 0; x < n && ok && r->cols; x++) {
            const Row *row = t->rows.items[pos[x]];
            bool yes = false;
            if (!fk_key_from(t, row->vals, row->rowid, r->cols, f->n, v)) continue;
            ok = fk_has_child(db, r->child, f, t, r->cols, v, &yes, err);
            if (!ok || !yes) continue;
            if (put_off(db, f)) note(&s->soon, r->child->name, r->fk, v, f->n);
            else ok = fk_failed_parent(db, t, r, v, false, err);
        }
    }
    for (size_t i = 0; i < refs.len; i++) free(refs.items[i].cols);
    vec_free(&refs);
    soon_over(s, ok);
    return ok;
}

/* ---- FK_AFTER: the end of a statement, COMMIT ---- */

static bool look(Db *db, const FkKey *k, DbError *err) {
    const Table *child = catalog_find(&db->catalog, k->child);
    if (!child || (size_t)k->fk >= child->fkeys.len || child->fkeys.items[k->fk].n != k->n) return true; /* (dropped since) */
    const ForeignKey *f = &child->fkeys.items[k->fk];
    const Table *parent = catalog_find(&db->catalog, f->parent);
    int *cols = parent ? fk_parent_key(parent, f) : NULL;
    if (parent && !cols) return fk_mismatch(k->child, f, ERR_AT_STATEMENT, err);
    bool yes = false;
    bool ok = !parent || fk_has_parent(db, parent, f, cols, k->vals, true, &yes, err);
    if (ok && !yes) {
        ok = fk_has_child(db, child, f, parent, cols, k->vals, &yes, err);
        if (ok && yes) ok = fk_failed_key(db, child, f, k->vals, err);
    }
    free(cols);
    return ok;
}

static bool look_all(Db *db, const HashMap *m, DbError *err) {
    size_t it = 0;
    const HmEntry *e;
    bool ok = true;
    while (ok && hm_next(m, &it, &e)) ok = look(db, e->value, err);
    return ok;
}

void fk_open(Db *db) {
    if (!fk_on(db)) return;
    struct FkState *s = db->fk;
    if (s->noting++ == 0) {
        s->alone = !db->in_txn || db->implicit_txn;
        fk_refs_clear(s);
    }
}

bool fk_close(Db *db, bool ok, DbError *err) {
    if (!fk_on(db)) return ok;
    struct FkState *s = db->fk;
    if (s->noting > 1) {
        s->noting--;
        return ok;
    }
    if (ok && s->bad.set) *err = s->bad, ok = false;
    ok = ok && look_all(db, &s->now, err);
    soon_over(s, ok);
    s->noting = 0;
    forget(s);
    return ok;
}

bool fk_end(Db *db, bool ok, DbError *err) {
    bool stay = !ok && db->failed == OC_FAIL; /* (the rows before the failing one) */
    DbError ferr = {0};
    if (!fk_close(db, ok || stay, &ferr) && (ok || stay)) {
        *err = ferr;
        ok = stay = db->partial = false;
    }
    txn_stmt_end(db, ok || stay);
    return ok;
}

bool fk_commit_ok(Db *db, DbError *err) { return !db->fk || look_all(db, &db->fk->later, err); }
