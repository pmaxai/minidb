/* Foreign keys: what ON DELETE and ON UPDATE do (fkey_int.h). */
#include "fkey_int.h"

#include <stdlib.h>
#include <string.h>

#include "cold_write.h"
#include "colindex.h"
#include "dml.h"
#include "inset.h"
#include "labels.h"
#include "store.h"
#include "temp.h"
#include "trigger.h"

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

void fk_moves_free(FkMoves *m) {
    free(m->parent);
    free(m->child);
    for (size_t i = 0; i < m->old.len; i++) row_unref(m->old.items[i]);
    for (size_t i = 0; i < m->now.len; i++) row_unref(m->now.items[i]);
    vec_free(&m->old);
    vec_free(&m->now);
}

/* ---- row by row ---- */

static void quoted(StrBuf *sb, const char *name) {
    sb_putc(sb, '"');
    for (const char *p = name; *p; p++) {
        if (*p == '"') sb_putc(sb, '"');
        sb_putc(sb, *p);
    }
    sb_putc(sb, '"');
}

/* What is done to the child of the row old, as a trigger of the parent's. */
static void action_sql(StrBuf *sb, const Table *parent, const Table *child, const ForeignKey *f, const int *cols, const Value *old, int action, bool update) {
    sb_printf(sb, "CREATE TRIGGER \"foreign key\" AFTER %s ON ", update ? "UPDATE" : "DELETE");
    quoted(sb, parent->name);
    const bool deletes = action == FK_CASCADE && !update;
    sb_puts(sb, deletes ? " BEGIN DELETE FROM " : " BEGIN UPDATE ");
    quoted(sb, child->name);
    for (int i = 0; i < f->n && !deletes; i++) {
        const Column *c = &child->cols[f->cols[i]];
        sb_puts(sb, i ? ", " : " SET ");
        quoted(sb, c->name);
        sb_puts(sb, " = ");
        if (action == FK_CASCADE) sb_puts(sb, "NEW."), quoted(sb, parent->cols[cols[i]].name);
        else sb_puts(sb, action == FK_SET_DEFAULT && c->default_sql ? c->default_sql : "NULL");
    }
    for (int i = 0; i < f->n; i++) {
        const Column *p = &parent->cols[cols[i]], *c = &child->cols[f->cols[i]];
        const Match how = fk_match_of(p, c, old[cols[i]]);
        sb_puts(sb, i ? " AND " : " WHERE ");
        sb_puts(sb, how == MATCH_NUMBER ? "CAST(OLD." : "OLD.");
        quoted(sb, p->name);
        sb_puts(sb, how == MATCH_NUMBER ? " AS NUMERIC) = " : how == MATCH_TEXT ? " = CAST(" : how == MATCH_AS_IS ? " = +" : " = ");
        quoted(sb, c->name);
        if (how == MATCH_TEXT) sb_puts(sb, " AS TEXT)");
    }
    sb_puts(sb, "; END");
}

/* For row i of m. */
static bool run_move(Db *db, const FkMoves *m, size_t i, DbError *err) {
    const Table *parent = catalog_find(&db->catalog, m->parent), *child = catalog_find(&db->catalog, m->child);
    if (!parent || !child || (size_t)m->fk >= child->fkeys.len) return true;
    const ForeignKey *f = &child->fkeys.items[m->fk];
    int *cols = fk_parent_key(parent, f);
    if (!cols) return true;
    bool ok;
    const Row *old = m->old.items[i];
    const int action = fk_action_of(db->fk, f, m->update);
    if (action == FK_RESTRICT) {
        Value *v = arena_alloc(&db->stmt_arena, sizeof *v * (size_t)f->n);
        bool yes = false;
        fk_key_from(parent, old->vals, old->rowid, cols, f->n, v);
        ok = fk_has_child(db, child, f, parent, cols, v, &yes, err);
        if (ok && yes) ok = fk_failed_parent(db, parent, &(FkRef){.child = child, .fk = m->fk, .cols = cols}, v, true, err);
    } else {
        StrBuf sql = {0};
        action_sql(&sql, parent, child, f, cols, old->vals, action, m->update);
        ok = trig_action(db, parent, sb_cstr(&sql), old, m->update ? m->now.items[i] : NULL, err);
        sb_free(&sql);
    }
    free(cols);
    return ok;
}

/* ---- for all rows at once ---- */

/* What f of child wants done: is it done by looking its column up, and by
 * changing (or deleting) the rows found? */
static bool set_ok(Db *db, const Table *parent, const Table *child, const ForeignKey *f, int action, bool update) {
    int *cols = fk_parent_key(parent, f);
    const Column *c = &child->cols[f->cols[0]];
    const bool ok = cols && f->n == 1 && !c->coll && fk_is_plain(parent, child, f, cols) &&
                    (action == FK_RESTRICT || (!has_triggers(db, child) && !child->conflicts)) &&
                    (action == FK_RESTRICT || (action == FK_CASCADE && !update) || (!c->gen_sql && f->cols[0] != child->ipk)) &&
                    (action != FK_SET_DEFAULT || !c->default_sql);
    free(cols);
    return ok;
}

/* Is col of t part of a key that others refer to? */
static bool referred(const Db *db, const Table *t, int col) {
    size_t it = 0;
    const HmEntry *e;
    bool yes = false;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const Table *c = e->value;
        for (size_t i = 0; i < c->fkeys.len; i++) {
            const ForeignKey *f = &c->fkeys.items[i];
            int *cols = same(f->parent, t->name) ? fk_parent_key(t, f) : NULL;
            for (int k = 0; cols && k < f->n; k++) yes |= cols[k] == col;
            free(cols);
        }
    }
    return yes;
}

typedef VEC(const Table *) Tables;

/* Table after table that actions reach, each by one foreign key only: then
 * no row is met twice, and the order does not show. */
static bool reach(Db *db, const Table *t, bool update, bool one, bool inside, Tables *seen) {
    size_t it = 0;
    const HmEntry *e;
    if (has_triggers(db, t) || t->conflicts || seen->len > 50) return false;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const Table *c = e->value;
        for (size_t i = 0; i < c->fkeys.len; i++) {
            const ForeignKey *f = &c->fkeys.items[i];
            const int action = same(f->parent, t->name) ? fk_action_of(db->fk, f, update) : FK_NO_ACTION;
            if (action == FK_NO_ACTION) continue;
            if (!set_ok(db, t, c, f, action, update)) return false;
            const bool deletes = action == FK_CASCADE && !update;
            size_t met = 0;
            for (size_t k = 1; k < seen->len; k++) met += seen->items[k] == c;
            if (met) return false;
            if (c == t || c == seen->items[0]) {
                /* (a tree: rows of it that the statement itself names are not counted when they went before) */
                if (c != t || !(deletes ? one || inside : one && !inside)) return false; /* (RESTRICT, too: a row deleted later may refer to it) */
                vec_push(seen, c);
                continue;
            }
            vec_push(seen, c);
            if (action == FK_RESTRICT) continue;
            if (deletes ? !reach(db, c, false, false, true, seen) : referred(db, c, f->cols[0])) return false;
        }
    }
    return true;
}

bool fk_sets_ok(Db *db, const Table *t, bool update, bool one, bool inside) {
    Tables seen = {0};
    vec_push(&seen, t);
    const bool ok = reach(db, t, update, one, inside, &seen);
    vec_free(&seen);
    return ok;
}

/* Rows of a child found by their parents' keys: positions, ascending, and
 * which key each has. */
typedef struct Hits {
    size_t *pos, *of, n, cap;
} Hits;

static void hit(Arena *a, Hits *h, size_t pos, size_t of) {
    if (h->n == h->cap) {
        const size_t cap = h->cap ? h->cap * 4 : 64;
        h->pos = arena_realloc(a, h->pos, sizeof *h->pos * h->cap, sizeof *h->pos * cap);
        h->of = arena_realloc(a, h->of, sizeof *h->of * h->cap, sizeof *h->of * cap);
        h->cap = cap;
    }
    h->pos[h->n] = pos;
    h->of[h->n++] = of;
}

static uint64_t key_hash(Value v) {
    if (v.type == VT_REAL && v.u.r >= -9e18 && v.u.r <= 9e18 && (double)(int64_t)v.u.r == v.u.r) v = v_int((int64_t)v.u.r);
    if (v.type == VT_INT) return mix64((uint64_t)v.u.i);
    if (v.type == VT_REAL) return hash_bytes(&v.u.r, sizeof v.u.r);
    return v.type == VT_VECTOR ? hash_bytes(v.u.v, sizeof(float) * v.n) : hash_bytes(v.u.s, v.n);
}

/* Every row of c looked up among the keys. */
static void hits_by_scan(Arena *a, const Table *c, int col, const Value *keys, size_t n, Hits *h) {
    size_t mask = 15;
    while (mask < n * 2) mask = mask * 2 + 1;
    uint32_t *slot = arena_alloc(a, sizeof *slot * (mask + 1)); /* (1 + number) */
    for (size_t i = 0; i < n; i++) {
        size_t s = key_hash(keys[i]) & mask;
        while (slot[s]) s = (s + 1) & mask;
        slot[s] = (uint32_t)i + 1;
    }
    for (size_t r = 0; r < c->rows.len; r++) {
        const Value v = c->rows.items[r]->vals[col];
        if (v.type == VT_NULL) continue;
        for (size_t s = key_hash(v) & mask; slot[s]; s = (s + 1) & mask) {
            if (value_compare(keys[slot[s] - 1], v)) continue;
            hit(a, h, r, slot[s] - 1);
            break;
        }
    }
}

static int by_pos(const void *x, const void *y, void *ud) {
    (void)ud;
    const size_t a = *(const size_t *)x, b = *(const size_t *)y;
    return (a > b) - (a < b);
}

static void sort_hits(Arena *a, Hits *h) {
    size_t *pair = arena_alloc_raw(a, sizeof *pair * 2 * (h->n + 1));
    bool sorted = true;
    for (size_t i = 0; i < h->n; i++) pair[2 * i] = h->pos[i], pair[2 * i + 1] = h->of[i], sorted &= !i || h->pos[i - 1] < h->pos[i];
    if (sorted) return;
    sort_with(pair, h->n, sizeof *pair * 2, by_pos, NULL);
    for (size_t i = 0; i < h->n; i++) h->pos[i] = pair[2 * i], h->of[i] = pair[2 * i + 1];
}

static Hits find_hits(Arena *a, Table *c, int col, const Value *keys, size_t n) {
    Hits h = {0};
    bool ok = !c->partial && n < c->rows.len / 16; /* (not made yet: the index is, the next time) */
    if (ok && !colidx_covers(c, col)) colidx_auto_add(c, col);
    for (size_t i = 0; i < n && ok; i++) {
        const uint32_t *pos;
        size_t m;
        ok = colidx_equal(c, col, keys[i], a, &pos, &m);
        for (size_t k = 0; ok && k < m; k++) hit(a, &h, pos[k], i);
    }
    if (ok) {
        sort_hits(a, &h);
    } else {
        h.n = 0;
        hits_by_scan(a, c, col, keys, n, &h);
    }
    return h;
}

/* What m's foreign key wants done to its table, for all rows of m. cold: that
 * is the stand-in of one that is not read. */
static bool act(Db *db, const FkMoves *m, Table *cold, DbError *err) {
    const Table *parent = catalog_find(&db->catalog, m->parent);
    Table *child = cold ? cold : db_table(db, m->child);
    if (!parent || !child) return true;
    Arena *a = &db->stmt_arena;
    const ForeignKey *f = &child->fkeys.items[m->fk];
    int *cols = fk_parent_key(parent, f);
    if (!cols) return true;
    const int key = cols[0], col = f->cols[0], action = fk_action_of(db->fk, f, m->update);
    free(cols);
    Value *keys = arena_alloc_raw(a, sizeof *keys * (m->old.len + 1));
    for (size_t i = 0; i < m->old.len; i++) keys[i] = apply_affinity(a, fk_value_at(parent, m->old.items[i]->vals, m->old.items[i]->rowid, key), child->cols[col].aff);
    if (cold && !cold_write_keys(db, cold, col, keys, m->old.len, err)) return false;
    Hits h = find_hits(a, child, col, keys, m->old.len);
    if (!h.n) return true;
    if (action == FK_RESTRICT) return fk_failed_parent(db, parent, &(FkRef){.child = child, .fk = m->fk, .cols = &(int){key}}, &keys[h.of[0]], true, err);
    Output count;
    out_init(&count, NULL, true);
    const char *table = arena_strndup(a, child->name, strlen(child->name)), *name = arena_strndup(a, child->cols[col].name, strlen(child->cols[col].name));
    bool ok;
    if (action == FK_CASCADE && !m->update) {
        Delete d = {.table = table, .table_off = ERR_AT_STATEMENT, .at = h.pos, .nat = h.n};
        ok = delete_rows(db, &d, &count, err);
    } else {
        Value **to = arena_alloc_raw(a, sizeof *to * h.n), *v = arena_alloc(a, sizeof *v * (m->old.len + 1));
        for (size_t i = 0; i < m->old.len; i++) {
            const Row *now = m->update && action == FK_CASCADE ? m->now.items[i] : NULL;
            v[i] = now ? fk_value_at(parent, now->vals, now->rowid, key) : v_null();
        }
        for (size_t i = 0; i < h.n; i++) to[i] = &v[h.of[i]];
        uint32_t off = ERR_AT_STATEMENT;
        Expr at = {.kind = EX_LITERAL, .off = ERR_AT_STATEMENT}, *e = &at;
        Update u = {.conflict = OC_ABORT, .table = table, .table_off = off, .cols = &name, .col_offs = &off, .exprs = &e, .n = 1, .at = h.pos, .nat = h.n, .to = to};
        ok = update_rows(db, &u, off, &count, err);
    }
    if (ok) db->total_changes += count.changes;
    out_free(&count);
    if (table_sort_pending()) db_sort_tables(db);
    return ok;
}

static bool run_set(Db *db, const FkMoves *m, DbError *err) {
    const Table *c = catalog_find(&db->catalog, m->child);
    const ForeignKey *f = c && (size_t)m->fk < c->fkeys.len ? &c->fkeys.items[m->fk] : NULL;
    const int action = f ? fk_action_of(db->fk, f, m->update) : FK_NO_ACTION;
    const bool moves = f && labels_hold(c, f->cols[0]) && action != FK_RESTRICT && (m->update || action != FK_CASCADE); /* (rows WITHOUT ROWID get other places) */
    Table *cold = moves ? NULL : cold_write_action(db, m->child);
    const bool ok = act(db, m, cold, err);
    if (cold) cold_write_done(db, cold, ok);
    return ok && fk_actions(db, true, err);
}

bool fk_actions(Db *db, bool sets, DbError *err) {
    if (!fk_on(db)) return true;
    struct FkState *s = db->fk;
    fk_refs_clear(s); /* (statements run next, and change the catalog) */
    if (s->bad.set) {
        *err = s->bad;
        return false;
    }
    if (!s->moves.len) return true;
    __typeof__(s->moves) moves = s->moves; /* (what these do makes new ones) */
    memset(&s->moves, 0, sizeof s->moves);
    bool ok = !sets || trig_enter(db, err);
    const bool entered = sets && ok;
    for (size_t i = 0; i < moves.len; i++) {
        FkMoves *m = &moves.items[i];
        if (ok && sets) {
            Nest n;
            nest_begin(db, &n, false);
            ok = run_set(db, m, err);
            nest_end(db, &n);
        }
        for (size_t k = 0; !sets && ok && k < m->old.len; k++) ok = run_move(db, m, k, err);
        fk_moves_free(m);
    }
    if (entered) trig_leave(db);
    vec_free(&moves);
    return ok;
}

bool fk_drop_rows(Db *db, const Table *t, DbError *err) {
    if (!fk_on(db)) return true;
    bool late = false;
    for (size_t i = 0; i < t->fkeys.len; i++) late |= t->fkeys.items[i].deferred;
    DbError ignored = {0};
    if (!fk_count_refs(db, t) && !(late && db->in_txn && !fk_commit_ok(db, &ignored))) return true; /* (the second: SQLite's way to settle its count) */
    Delete d = {.table = arena_strndup(&db->stmt_arena, t->name, strlen(t->name)), .table_off = ERR_AT_STATEMENT};
    db->fk->dropping = true;
    long long changes = 0;
    const bool ok = delete_quietly(db, &d, &changes, err);
    db->fk->dropping = false;
    db->last_changes = ok ? changes : 0; /* (as SQLite counts them) */
    if (ok) db->total_changes += changes;
    return ok;
}
