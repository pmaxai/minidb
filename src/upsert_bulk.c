/* INSERT … ON CONFLICT of many rows at once (insert_int.h upsert_bulk).
 *
 * Row by row, each upsert is a statement of its own: names bound,
 * constraints parsed, one row inserted or updated (4-9 us), and a savepoint
 * around them all. Here the rows go through three steps: every row's
 * defaults and generated columns; row after row, which row of the table, or
 * which new row before it, it meets, and what that row becomes (each sees
 * the rows before it, as in SQLite); then one INSERT of the new rows and one
 * UPDATE of the changed ones. Nothing is stored before the last step, so
 * whatever does not fit or fails is left to the slow way. */
#include "insert_int.h"

#include <string.h>

#include "keyidx.h"
#include "newkeys.h"

/* A row of the table that an upsert met: its position and values now. */
typedef struct Met {
    const Row *row;
    size_t pos;
    Value *now; /* NULL: as they were */
} Met;

typedef struct Bulk {
    Db *db;
    InsertBuf *b;
    Table *t;
    const Upsert *u;
    const TableKey *key; /* the clause's key (NULL: the rowid, or any) */
    bool any;            /* no target: every key counts */
    Cons cs;
    DbError err;         /* (nobody sees it, unless: */
    bool broken;         /* the last step failed after the first rows were stored) */
    UpsertRun *run;      /* DO UPDATE, bound */
    Value *out;          /* … the values of its SET for one row */
    int *target;         /* … the columns it sets */
    bool *changed;       /* … and the generated ones that follow */
    Value **full;        /* the new rows; a DO UPDATE of one puts its new values here */
    int64_t *rowids;
    bool *skip;          /* not a new row (it met another) */
    NewKeys *keys;       /* of the new rows so far */
    Met *met;
    size_t nmet, cap;    /* cap: a power of two, slots */
    uint32_t *slot;      /* 1 + number in met, by the row's address */
} Bulk;

/* May e of the clause be worked out before the rows are stored? */
static bool early(Bulk *k, const Expr *e) {
    return !e || expr_restricted_ok(e, "", NO_NONDET | (upsert_reads_changing(k->db, k->t, e) ? 0 : SUBS_ARE_FINE), &k->err);
}

/* Is the table, the clause and what it sets something this can do? */
static bool fits(Bulk *k) {
    const Table *t = k->t;
    const Upsert *u = k->u;
    const Insert *ins = k->b->ins;
    Arena *a = k->b->a;
    if (ins->nups != 1 || ins->conflict != OC_NONE || t->conflicts || t->fts || table_cold(t) || t->partial || t->unsorted || k->db->ret ||
        t->xindexes.len || (u->do_update && !u->ntarget)) {
        return false;
    }
    k->any = !u->ntarget;
    if (!k->any && !upsert_key(t, u, &k->key, &k->err)) return false;
    k->target = arena_alloc(a, sizeof(int) * (size_t)(u->n + 1));
    k->changed = arena_alloc(a, (size_t)t->ncols + 1);
    for (int i = 0; i < (u->do_update ? u->n : 0); i++) {
        const int c = k->target[i] = table_find_column(t, u->cols[i]);
        if (c < 0 || c == t->ipk || t->cols[c].gen_sql || !early(k, u->exprs[i])) return false;
        k->changed[c] = true;
    }
    if (u->do_update && !early(k, u->where)) return false;
    for (size_t x = 0; x < t->keys.len; x++) { /* (the keys of rows have to stay) */
        for (int j = 0; j < t->keys.items[x].n; j++) {
            const int c = t->keys.items[x].cols[j];
            if (c < 0 || k->changed[c] || (u->do_update && t->cols[c].gen_sql)) return false;
        }
    }
    return true;
}

/* The place of row in met (a new one, if it was not there). */
static Met *met_row(Bulk *k, const Row *row) {
    size_t i = (size_t)(((uintptr_t)row >> 4) * 0x9E3779B97F4A7C15ULL >> 20) & (k->cap - 1);
    for (; k->slot[i]; i = (i + 1) & (k->cap - 1)) {
        if (k->met[k->slot[i] - 1].row == row) return &k->met[k->slot[i] - 1];
    }
    Met *m = &k->met[k->nmet++];
    *m = (Met){row, (size_t)row_position(k->t, row), NULL};
    k->slot[i] = (uint32_t)k->nmet;
    return m;
}

/* What new row r meets on key number x (-1: the rowid): a row of the table
 * (*hit) or a new row before it (*j). */
static bool meets(Bulk *k, int x, size_t r, bool known, const Row **hit, size_t *j) {
    if (x < 0 && !known) return false; /* (it gets a free one) */
    uint64_t h;
    if (!newkeys_hash(k->keys, x, r, &h)) return false;
    *hit = x < 0 ? row_with_rowid(k->t, k->rowids[r]) : row_with_key(k->t, &k->t->keys.items[x], k->full[r], true);
    *j = *hit ? SIZE_MAX : newkeys_find(k->keys, x, r);
    return *hit || *j != SIZE_MAX;
}

/* DO UPDATE on a row with the values old: the new ones (now: where they go,
 * may be old itself; NULL: a new place); NULL when it does not apply, *ok =
 * false when that cannot be done here (some may be in now already). */
static Value *updated(Bulk *k, const Value *old, Value *now, int64_t rowid, size_t r, bool known, bool *ok) {
    const Table *t = k->t;
    const Upsert *u = k->u;
    Arena *a = k->b->a;
    const Value *excl = insert_excluded(k->b, u, r, k->full[r], k->rowids[r], known, rowid);
    Value *out = k->out;
    bool apply;
    *ok = upsert_values(k->run, old, rowid, excl, k->rowids[r], out, &apply, &k->err);
    if (!*ok || !apply) return NULL;
    if (!now) {
        now = arena_alloc_raw(a, sizeof(Value) * (size_t)(t->ncols + 1));
        memcpy(now, old, sizeof(Value) * (size_t)t->ncols);
        now[t->ncols] = v_int(rowid);
    }
    *ok = false;
    for (int i = 0; i < u->n; i++) {
        if (!convert_for_column(a, t, k->target[i], out[i], &now[k->target[i]], &k->err, k->b->off)) return NULL;
    }
    for (int g = 0; g < k->cs.ngens; g++) {
        const int c = k->cs.gen_order[g];
        Value v;
        if (!k->changed[c]) continue;
        if (!cons_generated(&k->cs, c, now, rowid, &v) || !convert_for_column(a, t, c, v, &now[c], &k->err, k->b->off)) return NULL;
    }
    *ok = cons_row_checks(&k->cs, now, rowid, OC_NONE, k->b->off, &k->err) == 1;
    return now;
}

/* What becomes of each row; false: not here. */
static bool work_out(Bulk *k, long long *changes, int64_t *last) {
    Table *t = k->t;
    const size_t n = k->b->rows.len;
    int64_t top = table_top_rowid(t); /* the largest rowid so far, */
    bool none = !t->rows.len && !t->autoinc; /* … or there is none: the first one is, also a negative one */
    for (size_t r = 0; r < n; r++) {
        Value *raw = k->b->rows.items[r], *full = k->full[r];
        int64_t rowid = 0;
        const bool known = insert_rowid(k->b, raw, full, &rowid);
        if (top == INT64_MAX) return false;
        const int64_t own = k->rowids[r] = known ? rowid : top + 1;
        if (!cons_number_ok(&k->cs, full, k->b->off, &k->err)) return false;
        if (t->ipk >= 0) {
            full[t->ipk] = v_int(own);
            if (!known && !cons_late(&k->cs, full, own, k->b->off, &k->err)) return false;
        }
        if (cons_row_checks(&k->cs, full, own, OC_NONE, k->b->off, &k->err) != 1) return false;
        const Row *hit = NULL;
        size_t j = SIZE_MAX;
        bool met = (k->any || !k->key) && meets(k, -1, r, known, &hit, &j);
        for (size_t x = 0; x < t->keys.len && !met; x++) {
            if (k->any || &t->keys.items[x] == k->key) met = meets(k, (int)x, r, known, &hit, &j);
        }
        if (!met) {
            k->skip[r] = false;
            newkeys_add(k->keys, r);
            if (none || own > top) top = own;
            none = false;
            ++*changes;
            continue;
        }
        if (t->autoinc && own > top) top = own; /* (the number is used up) */
        if (!k->u->do_update) continue;
        bool ok;
        Met *m = hit ? met_row(k, hit) : NULL;
        const Value *old = !m ? k->full[j] : m->now ? m->now : hit->vals;
        Value *now = updated(k, old, m ? m->now : k->full[j], m ? hit->rowid : k->rowids[j], r, known, &ok);
        if (!ok) return false;
        if (!now) continue;
        if (m) m->now = now;
        else k->full[j] = now;
        ++*changes;
    }
    *last = top;
    return true;
}

static bool store(Bulk *k) {
    Db *db = k->db;
    Arena *a = k->b->a;
    const Table *t = k->t;
    const Upsert *u = k->u;
    Output out;
    InsertBuf fresh = *k->b;
    memset(&fresh.rows, 0, sizeof fresh.rows);
    fresh.filled = true;
    for (size_t r = 0; r < k->b->rows.len; r++) {
        if (!k->skip[r]) vec_push(&fresh.rows, k->full[r]);
    }
    const int64_t was = db->last_insert_rowid;
    out_init(&out, NULL, true);
    const bool ok = !fresh.rows.len || insert_store(db, &fresh, &out, &k->err);
    out_free(&out);
    vec_free(&fresh.rows);
    if (!ok) { /* (a row that breaks another key: nothing was stored) */
        db->last_insert_rowid = was;
        db->failed = OC_NONE;
        return false;
    }
    Update up = {.conflict = OC_ABORT, .table = t->name, .alias = u->alias, .table_off = k->b->off, .cols = u->cols, .col_offs = u->col_offs, .exprs = u->exprs, .n = u->n};
    up.at = arena_alloc_raw(a, sizeof *up.at * (k->nmet + 1));
    up.to = arena_alloc_raw(a, sizeof *up.to * (k->nmet + 1));
    for (size_t i = 0; i < k->nmet; i++) {
        const Met *m = &k->met[i];
        if (!m->now) continue;
        Value *to = arena_alloc_raw(a, sizeof *to * (size_t)(u->n + 1));
        for (int c = 0; c < u->n; c++) to[c] = m->now[k->target[c]];
        up.at[up.nat] = m->pos;
        up.to[up.nat++] = to;
    }
    if (!up.nat) return true;
    out_init(&out, NULL, true);
    k->broken = !exec_update(db, &up, k->b->off, &out, &k->err); /* (its rows passed every check already) */
    out_free(&out);
    return true;
}

bool upsert_bulk(Db *db, InsertBuf *b, long long *changes, DbError *err) {
    const size_t n = b->rows.len;
    Arena *a = b->a;
    Bulk k = {.db = db, .b = b, .t = b->t, .u = b->ins->ups};
    if (n < 2 || n > UINT32_MAX / 4 || !fits(&k)) return false;
    Table *t = k.t;
    SourceList sl;
    Source src;
    if (!single_source(db, t->name, 0, b->off, &sl, &src, &k.err) || src.t != t || !cons_prepare(db, t, &sl, &k.cs, &k.err)) return false;
    InsertBuf all = *b;
    memset(&all.rows, 0, sizeof all.rows);
    const size_t width = sizeof(Value) * (size_t)(t->ncols + 1);
    for (size_t r = 0; r < n; r++) vec_push(&all.rows, memcpy(arena_alloc_raw(a, width), b->rows.items[r], width));
    bool ok = insert_fill(&all, &k.cs, &k.err);
    k.full = arena_alloc_raw(a, sizeof *k.full * n);
    memcpy(k.full, all.rows.items, sizeof *k.full * n);
    vec_free(&all.rows);
    if (!ok) return false;
    for (int g = 0; g < k.cs.ngens; g++) { /* (each after the ones it reads) */
        const int c = k.cs.gen_order[g];
        if (cons_gen_reads(&k.cs, c, k.changed)) k.changed[c] = true;
    }
    if (k.u->do_update && !(k.run = upsert_run(db, t, k.u, &k.err))) return false;
    k.out = arena_alloc_raw(a, sizeof *k.out * (size_t)(k.u->n + 1));
    k.rowids = arena_alloc_raw(a, sizeof *k.rowids * n);
    k.skip = arena_alloc_raw(a, n);
    memset(k.skip, true, n);
    for (k.cap = 16; k.cap < 2 * n;) k.cap *= 2;
    k.slot = arena_alloc(a, sizeof *k.slot * k.cap);
    k.met = arena_alloc_raw(a, sizeof *k.met * n);
    bool *not_asked = arena_alloc(a, t->keys.len + 1);
    for (size_t x = 0; x < t->keys.len; x++) not_asked[x] = !k.any && &t->keys.items[x] != k.key;
    k.keys = newkeys_new(t, n, k.full, k.rowids, k.skip, not_asked, NULL);
    int64_t last = 0;
    ok = work_out(&k, changes, &last);
    newkeys_free(k.keys);
    ok = ok && store(&k);
    if (k.broken) *err = k.err;
    if (!ok) *changes = 0;
    else if (t->autoinc && last > t->last_rowid) t->last_rowid = last;
    return ok;
}
