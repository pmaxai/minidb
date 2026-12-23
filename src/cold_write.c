#include "cold_write.h"

#include "btree.h"
#include "cold_int.h"
#include "colindex.h"
#include "rows.h"
#include "store.h"

#include <string.h>

/* No subquery in e (nor anything else that could read a table). */
static bool plain(const Expr *e) {
    if (!e) return true;
    if (e->sub || e->win || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->kind == EX_MATCH) return false;
    if (!plain(e->a) || !plain(e->b) || !plain(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!plain(e->args[i])) return false;
    }
    return true;
}

static const char *target_table(const Stmt *st) {
    if (st->explain || st->nctes || returning_may_fail(st)) return NULL; /* (undoing needs the table) */
    if (st->kind == ST_DELETE) return plain(st->del->where) ? st->del->table : NULL;
    if (st->kind == ST_UPDATE) {
        const Update *u = st->update;
        if (u->conflict == OC_FAIL || u->conflict == OC_ROLLBACK || !plain(u->where)) return NULL;
        for (int i = 0; i < u->n; i++) {
            if (!plain(u->exprs[i])) return NULL;
        }
        return u->table;
    }
    if (st->kind != ST_INSERT) return NULL;
    const Insert *ins = st->insert;
    if (ins->conflict == OC_FAIL || ins->conflict == OC_ROLLBACK || ins->nups || ins->select) return NULL;
    for (int r = 0; r < ins->nrows; r++) {
        if (ins->lits && ins->lits[r]) continue;
        for (int i = 0; i < ins->row_len; i++) {
            if (!plain(ins->rows[r][i])) return NULL;
        }
    }
    return ins->table;
}

/* UPDATE OR REPLACE t SET <its rowid>: may go on row by row, in a savepoint
 * (dml_change.c update_by_rowid), which needs the table itself. */
static bool replaces_rowids(const Table *t, const Update *u) {
    for (int i = 0; u->conflict == OC_REPLACE && i < u->n; i++) {
        const int c = table_find_column(t, u->cols[i]);
        if (c < 0 || c == t->ipk) return true;
    }
    return false;
}

/* A change through a stand-in is a commit of its own; with others waiting,
 * a table in memory would take part in a group (commits.h). What a sync
 * takes, 60-100 us, in rows read while the whole table is. */
enum { SYNC_ROWS = 500 };

Table *cold_write_begin(Db *db, const Stmt *st) {
    if (!db->pager || db->hub || db->in_txn) return NULL;
    const char *name = target_table(st);
    Table *t = name ? catalog_find(&db->catalog, name) : NULL;
    if (!t || !t->cold || t->root_rows < LARGE_TABLE_ROWS || t->view_sql || t->last_rowid == INT64_MAX ||
        t->refs != 1 || table_changed(t) || t->conflicts || !cold_charge(t, db->group.more ? SYNC_ROWS : 0)) {
        return NULL;
    }
    if (st->kind == ST_UPDATE && replaces_rowids(t, st->update)) return NULL;
    Table *to = table_shell(t);
    to->cold = false;
    to->mem_gen = to->root_gen;
    to->origin = t;
    catalog_put(&db->catalog, to);
    return to;
}

static bool filled(const Table *t) { return t->cold_work != 0; }

/* All rows of the table into the stand-in, which is a table like any
 * other then. */
static bool fill_whole(Db *db, Table *to) {
    Table *t = to->origin;
    if (!store_ready(db, t)) return false;
    rows_share(t, to);
    to->mem_gen = t->mem_gen;
    to->cold_work = 1;
    to->partial = false;
    table_touch_ordered(to);
    return true;
}

static bool fill_need(Db *db, Table *to, const Need *need) {
    to->partial = true;
    return cold_read(db, to->origin, to, need);
}

bool cold_write_rows(Table *t, const SourceList *sl, Expr *where, EvalCtx *ctx, bool whole) {
    if (!t->origin || filled(t)) return true;
    Db *db = ctx->db;
    Need need;
    bool ok = true;
    Scan sc;
    scan_init(&sc, sl, NULL, ctx);
    if (!whole && cold_find_need(&sc, t->origin, where, &need, &ok) && ok && need.n <= t->origin->root_rows / 4 &&
        cold_charge(t->origin, need.ids ? (uint64_t)need.nids * cold_descent(db, t->origin) : need.n + 32)) {
        ok = fill_need(db, t, &need);
    } else if (ok) {
        ok = fill_whole(db, t);
        /* (an index the file does not have, made now, serves the next ones) */
        if (ok && !whole && (need.make.k || need.make.xp)) cold_make_index(db, t, &need.make);
    }
    return ok || cold_unreadable(&sc);
}

uint64_t cold_delete_all(Table *t) {
    if (!t->origin || filled(t)) return 0;
    t->cold_work = 1;
    t->partial = false;
    t->last_rowid = 0;
    table_log_all(t);
    table_touch(t);
    return t->root_rows;
}

typedef VEC(int64_t) RowIds;

static bool add_id(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)data, (void)len;
    vec_push((RowIds *)ud, rowid);
    return true;
}

/* The first two items of unique index ix for a new row, as prefixes; false:
 * the row is not in it, or equal to none (a NULL); *ok = false: an item
 * cannot be computed. */
static bool new_key(EvalCtx *ctx, const Table *t, const Index *ix, const Value *row, KeyPair *p, bool *ok) {
    uint64_t q[2] = {0, 0};
    ctx->row = row;
    ctx->rowid = t->ipk >= 0 && row[t->ipk].type == VT_INT ? row[t->ipk].u.i : 0;
    for (int i = 0; ix->xp && i < ix->xp->nreads && t->ipk >= 0; i++) {
        if (ix->xp->reads[i] == t->ipk && row[t->ipk].type != VT_INT) return *ok = false; /* (its number comes later) */
    }
    if (ix->xp && ix->xp->where) {
        Value w;
        *ok = eval_expr(ctx, ix->xp->where, &w);
        if (!*ok || value_truth(w) != 1) return false;
    }
    for (int i = 0; i < 2 && i < ix->n; i++) {
        Value v;
        if (ix->k) v = row[ix->k->cols[i]];
        else if (!eval_expr(ctx, ix->xp->e[i], &v)) return *ok = false;
        if (v.type == VT_NULL) return false;
        if (ix->k && ix->k->cols[i] == t->ipk) return false; /* (the rowid is unique itself) */
        q[i] = colidx_prefix(ix->xp ? value_coll_key(ctx->arena, v, ix->xp->coll[i]) : v);
    }
    *p = (KeyPair){q[0], q[0], q[1], ix->n > 1 ? q[1] : UINT64_MAX};
    return true;
}

/* The rows of t's table in the file that may have the key of a new row in
 * unique index ix go into ids; false: not known. */
static bool equal_rows(Db *db, Arena *a, Table *t, const Index *ix, Value *const *rows, size_t n, RowIds *ids, Index *make) {
    EvalCtx ctx;
    DbError err = {0};
    eval_ctx_for(&ctx, db, NULL, &err);
    KeyPair *p = arena_alloc_raw(a, sizeof *p * (n + 1));
    int m = 0;
    bool ok = true;
    for (size_t r = 0; r < n && ok; r++) m += new_key(&ctx, t, ix, rows[r], &p[m], &ok);
    if (!ok) return false;
    if (!m) return true;
    const Table *from = t->origin;
    Need need = {0};
    ColdIndex c;
    uint64_t total;
    if (!cold_index_open(db, from, ix, &c)) {
        if (c.missing) *make = *ix;
        return false;
    }
    if (!cold_index_count(&c, a, p, m, cold_index_most(db, from), &total) || !cold_index_ids(&c, a, &need)) return false;
    for (int i = 0; i < need.nids; i++) vec_push(ids, need.ids[i]);
    return true;
}

bool cold_insert_rows(Db *db, Table *t, Value *const *rows, size_t n, int rowid_col, DbError *err) {
    if (!t->origin || filled(t)) return true;
    Arena *a = &db->stmt_arena;
    const Table *from = t->origin;
    RowIds ids = {0};
    bool known = n < from->root_rows, ok = true;
    for (size_t r = 0; r < n && known; r++) { /* rowids given that may be taken (larger ones are free) */
        Value v = rowid_col >= 0 ? rows[r][rowid_col] : v_null();
        if (v.type == VT_INT && v.u.i <= from->last_rowid) vec_push(&ids, v.u.i);
        else if (v.type != VT_INT && v.type != VT_NULL) known = false; /* (an error; as ever) */
        else if (v.type == VT_INT && v.u.i == INT64_MAX) known = false;
    }
    Index make = {0};
    int nxp;
    const XPath *xp = xpaths_of(db, t, &nxp);
    for (size_t k = 0; k < t->keys.len && known; k++) {
        const TableKey *key = &t->keys.items[k];
        bool values = key->cols[0] == t->ipk; /* (an order by prefixes is that of BINARY: other collations have their value index) */
        for (int x = 0; x < nxp && !values; x++) values = xp[x].seq == key->seq;
        if (!values) known = equal_rows(db, a, t, &(Index){.k = key, .unique = true, .n = key->n}, rows, n, &ids, &make);
    }
    for (int x = 0; x < nxp && known; x++) {
        if (xp[x].unique) known = equal_rows(db, a, t, &(Index){.xp = &xp[x], .unique = true, .n = xp[x].n}, rows, n, &ids, &make);
    }
    if (known) {
        /* the last row there is after OR REPLACE deleted some: the next
         * rowid is one more */
        uint64_t last = ids.len + 1 < from->root_rows ? ids.len + 1 : from->root_rows;
        known = bt_slice(db->pager, from->root, from->root_rows - last, last, add_id, &ids);
    }
    if (known && cold_charge(t->origin, ids.len * cold_descent(db, from))) {
        Need need = {.ids = ids.items, .nids = cold_unique_ids(ids.items, ids.len)};
        ok = fill_need(db, t, &need);
    } else {
        ok = fill_whole(db, t);
        if (ok && (make.k || make.xp)) cold_make_index(db, t, &make);
    }
    vec_free(&ids);
    if (ok) return true;
    db->load_failed = true;
    return db_error(err, "internal_error", ERR_AT_STATEMENT, "statement failed");
}

typedef struct LastRow {
    const Table *t;
    int64_t last;
    bool found;
} LastRow;

static bool logged(const Table *t, int64_t rowid) {
    for (size_t i = 0; i < t->log.len; i++) {
        if (t->log.items[i] == rowid) return true;
    }
    return false;
}

static bool last_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)data, (void)len;
    LastRow *l = ud;
    if (!logged(l->t, rowid)) l->last = rowid, l->found = true; /* (rows come in ascending order) */
    return true;
}

void cold_write_settle(Db *db, Table *t) {
    if (!t->partial || !t->last_unsure) return;
    /* the largest rowid left: of the rows here, or the last one in the
     * file that this statement did not touch */
    LastRow l = {t, 0, false};
    uint64_t end = t->root_rows;
    while (end && !l.found) {
        uint64_t n = end < 64 ? end : 64;
        if (!bt_slice(db->pager, t->root, end - n, n, last_row, &l)) break;
        end -= n;
    }
    if (t->rows.len) {
        int64_t m = t->rows.items[t->rows.len - 1]->rowid;
        if (!l.found || m > l.last) l.last = m;
    }
    t->last_rowid = l.last;
    t->last_unsure = false;
}

void cold_write_end(Db *db, Table *t, bool ok) {
    Table *was = t->origin;
    t->origin = NULL;
    if (filled(t) && !t->partial) { /* all rows are here: it is the table now */
        t->cold_work = 0;
        table_free(was);
        return;
    }
    if (ok) { /* (t->tree, shared, is the new one already) */
        was->root = t->root;
        was->root_gen = t->root_gen;
        was->root_rows = t->root_rows;
        was->last_rowid = t->last_rowid;
        was->log_from = t->log_from + t->log.len;
        was->log_all = t->log_all;
    }
    catalog_put(&db->catalog, was);
    table_free(t);
}
