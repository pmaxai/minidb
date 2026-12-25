#include "cold_write.h"

#include "ast_copy.h"
#include "astwalk.h"
#include "btree.h"
#include "cold_int.h"
#include "colindex.h"
#include "dml.h"
#include "fkey.h"
#include "labels.h"
#include "rows.h"
#include "store.h"
#include "temp.h"
#include "trigger.h"

#include <string.h>

/* No MATCH in e, and no subquery that lists tables (which would show the
 * stand-in). */
static bool plain(const Expr *e) {
    static const char *const lists[] = {"minidb_schema", "minidb_branches", "minidb_sessions", "sqlite_schema", "sqlite_master", "sqlite_sequence"};
    if (!e) return true;
    if (e->win || e->kind == EX_MATCH || !plain(e->a) || !plain(e->b) || !plain(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!plain(e->args[i])) return false;
    }
    for (size_t i = 0; e->sub && i < sizeof lists / sizeof *lists; i++) {
        if (select_reads_table(e->sub, lists[i])) return false;
    }
    return true;
}

/* Could e, which is computed while the rows of table `name` change, read
 * it: by its name, a view's or a WITH table's? */
static bool may_read(const Db *db, const Stmt *st, const Expr *e, const char *name) {
    if (!expr_has_subquery(e)) return false;
    if (st->nctes || expr_reads_table(e, name)) return true;
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&db->catalog.tables, &it, &he)) {
        const Table *t = he->value;
        if (t->view_sql && expr_reads_table(e, t->name)) return true;
    }
    return false;
}

static const char *target_table(Db *db, const Stmt *st) {
    if (st->explain || returning_may_fail(st)) return NULL; /* (undoing needs the table) */
    if (st->kind == ST_DELETE) return plain(st->del->where) ? st->del->table : NULL;
    if (st->kind == ST_UPDATE) {
        const Update *u = st->update;
        if (u->conflict == OC_FAIL || u->conflict == OC_ROLLBACK || !plain(u->where)) return NULL;
        for (int i = 0; i < u->n; i++) {
            if (!plain(u->exprs[i]) || (!u->from && may_read(db, st, u->exprs[i], u->table))) return NULL;
        }
        return u->table;
    }
    if (st->kind != ST_INSERT) return NULL;
    const Insert *ins = st->insert;
    const Table *into = catalog_find(&db->catalog, ins->table);
    if (ins->conflict == OC_FAIL || ins->conflict == OC_ROLLBACK || ins->nups || (into && is_fts_command(into, ins))) return NULL; /* (these make their own) */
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

bool cold_write_moves(const Table *t, const Update *u) {
    for (int i = 0; t->norowid && i < u->n; i++) {
        if (labels_hold(t, table_find_column(t, u->cols[i]))) return true;
    }
    return false;
}

/* A change through a stand-in is a commit of its own; with others waiting,
 * a table in memory would take part in a group (commits.h). What a sync
 * takes, 60-100 us, in rows read while the whole table is; as much is
 * counted for one of many within a statement, which are quick in memory. */
enum { SYNC_ROWS = 500 };

/* A statement that reads nothing but the table's rows it changes. */
static bool alone(const Stmt *st) {
    if (st->nctes) return false;
    if (st->kind == ST_DELETE) return !expr_has_subquery(st->del->where);
    if (st->kind == ST_UPDATE) {
        const Update *u = st->update;
        if (u->from || expr_has_subquery(u->where)) return false;
        for (int i = 0; i < u->n; i++) {
            if (expr_has_subquery(u->exprs[i])) return false;
        }
        return true;
    }
    const Insert *ins = st->insert;
    if (ins->select) return false;
    for (int r = 0; r < ins->nrows; r++) {
        for (int i = 0; i < ins->row_len && !(ins->lits && ins->lits[r]); i++) {
            if (expr_has_subquery(ins->rows[r][i])) return false;
        }
    }
    return true;
}

/* t, kept by the transaction, goes on; st NULL: for an action of a foreign key. */
static Table *again(Db *db, const Stmt *st, Table *t) {
    enum { FEW = 4096 }; /* (each statement looks at all rows that are here) */
    if (t->rows.len > FEW || t->unsorted || (st && !alone(st))) return NULL;
    if (t->txn_level != txn_level(db)) t = cold_part_copy(db, t); /* (a snapshot has it) */
    Table *file = table_shell(t);
    file->log.len = 0;
    file->cold_work = t->part_work;
    if (!cold_charge(file, 0)) {
        table_free(file);
        return NULL;
    }
    db->part_file = t->origin = file;
    t->part = t->cold = false;
    t->cold_work = 0;
    return t;
}

/* Is the table one that may be changed through a stand-in? */
static Table *may_stay(Db *db, const char *name) {
    Table *t = name && db->pager && !db->hub ? catalog_find(&db->catalog, name) : NULL;
    return t && table_cold(t) && t->root_rows >= LARGE_TABLE_ROWS && !t->view_sql && t->last_rowid != INT64_MAX && t->refs == 1 &&
           (!table_changed(t) || t->part) && !t->conflicts ? t : NULL;
}

static Table *begin(Db *db, const Stmt *st, Table *t, bool inner) {
    if (!cold_charge(t, inner || db->group.more ? SYNC_ROWS : 0)) return NULL;
    fk_tables_changed(db);
    if (t->part) return again(db, st, t);
    Table *to = table_shell(t);
    to->cold = false;
    to->mem_gen = to->root_gen;
    to->origin = t;
    to->txn_level = txn_level(db);
    catalog_put(&db->catalog, to);
    return to;
}

Table *cold_write_begin(Db *db, const Stmt *st, bool inner) {
    Table *t = may_stay(db, db->pager && !db->hub ? target_table(db, st) : NULL);
    bool later;
    if (!t || (st->kind == ST_UPDATE && (replaces_rowids(t, st->update) || cold_write_moves(t, st->update))) || !trig_none(db, t, st) || !fk_leaves_cold(db, t, st, &later)) return NULL;
    if (!later) return begin(db, st, t, inner);
    db->noted = st;
    return NULL;
}

Table *cold_write_noted(Db *db) {
    const Stmt *st = db->noted;
    db->noted = NULL;
    Table *t = st ? may_stay(db, target_table(db, st)) : NULL;
    return t ? begin(db, st, t, false) : NULL;
}

Table *cold_write_action(Db *db, const char *table) {
    Table *t = may_stay(db, table);
    return t ? begin(db, NULL, t, true) : NULL;
}

bool cold_write_few(Db *db, const Table *t, size_t n) {
    return table_cold(t) && may_stay(db, t->name) == t && n <= t->root_rows / (4 * SYNC_ROWS); /* (two times each, and what the triggers do) */
}

static bool filled(const Table *t) { return t->cold_work != 0; }

Table *cold_write_source(Db *db, Table *t, DbError *err) {
    Table *was = t->origin, *c = cold_source(db, was);
    if (c || store_ready(db, was)) return c ? c : was;
    db->load_failed = true;
    db_error(err, "internal_error", ERR_AT_STATEMENT, "statement failed");
    return NULL;
}

/* All rows of the table into the stand-in, which is a table like any
 * other then. */
static bool fill_whole(Db *db, Table *to) {
    Table *t = to->origin;
    if (to->partial) { /* (kept by a transaction) */
        to->cold_work = 1;
        return cold_write_complete(db, to);
    }
    if (!store_ready(db, t)) return false;
    rows_share(t, to);
    to->mem_gen = t->mem_gen;
    to->cold_work = 1;
    to->partial = false;
    table_touch_ordered(to);
    return true;
}

static bool fill_need(Db *db, Table *to, const Need *need) {
    if (to->partial) return cold_write_more(db, to, need);
    to->partial = true;
    return cold_read(db, to->origin, to, need);
}

const Expr *cold_write_asked(Db *db, const Table *t, const Expr *where) {
    return !t->origin || filled(t) || !where || expr_has_subquery(where) ? NULL : ast_copy_expr(&db->stmt_arena, where, NULL, NULL);
}

typedef struct FoundIds {
    Arena *a;
    int64_t *id;
    int n, cap;
} FoundIds;

static bool no_names(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static bool found_id(RowSink *k, const Value *vals) {
    FoundIds *f = k->ud;
    if (f->n < f->cap && vals[0].type == VT_INT) f->id[f->n++] = vals[0].u.i;
    return true;
}

/* The rows of the table in the file that WHERE keeps, by a scan that keeps
 * no row; false: too many of them, or an error (which the statement meets
 * again). */
static bool scanned(Db *db, const Table *t, const Source *src, const Expr *asked, Need *need) {
    const uint64_t most = cold_index_most(db, t->origin);
    Arena *a = &db->stmt_arena;
    FoundIds f = {a, NULL, 0, (int)most + 1};
    f.id = arena_alloc_raw(a, sizeof *f.id * ((size_t)f.cap + 1));
    Select *q = arena_alloc(a, sizeof *q);
    Expr *id = arena_alloc(a, sizeof *id), *limit = arena_alloc(a, sizeof *limit);
    *id = (Expr){.kind = EX_COLUMN, .name = OWN_ROWID, .table = src->name};
    *limit = (Expr){.kind = EX_LITERAL, .lit = v_int(f.cap)};
    q->ncols = q->nfrom = 1;
    q->cols = arena_alloc(a, sizeof *q->cols * 2);
    q->cols[0] = (ResultCol){id, NULL, "rowid"};
    q->from = arena_alloc(a, sizeof *q->from * 2);
    q->from[0].name = t->name;
    q->from[0].alias = src->name;
    q->where = (Expr *)asked;
    q->limit = limit;
    DbError err = {0};
    RowSink sink = {.begin = no_names, .row = found_id, .ud = &f, .err = &err};
    if (!run_select(db, q, &sink, &err, NULL) || f.n == f.cap) return false;
    *need = (Need){.ids = f.id, .nids = cold_unique_ids(f.id, (size_t)f.n)};
    return true;
}

bool cold_write_rows(Table *t, const SourceList *sl, Expr *where, const Expr *asked, EvalCtx *ctx, bool whole) {
    if (!t->origin || filled(t)) return true;
    Db *db = ctx->db;
    Need need;
    bool ok = true;
    Scan sc;
    scan_init(&sc, sl, NULL, ctx);
    if (!table_cold(t->origin)) whole = true; /* (a subquery had it read) */
    if (!whole && cold_find_need(&sc, t->origin, where, &need, &ok) && ok && need.n <= t->origin->root_rows / 4 &&
        cold_charge(t->origin, cold_cost(db, t->origin, &need))) {
        ok = fill_need(db, t, &need);
    } else if (ok && !whole && asked && !need.make.k && !need.make.xp && cold_stream_pays(db, t->origin) && scanned(db, t, &sl->src[0], asked, &need) && table_cold(t->origin)) {
        ok = fill_need(db, t, &need);
    } else if (ok) {
        ok = fill_whole(db, t);
        /* (an index the file does not have, made now, serves the next ones) */
        if (ok && !whole && (need.make.k || need.make.xp)) cold_make_index(db, t, &need.make);
    }
    return ok || cold_unreadable(&sc);
}

bool cold_write_rowid(Db *db, Table *t, int64_t rowid, DbError *err) {
    if (filled(t)) return true;
    Need need = {.ids = &rowid, .nids = 1};
    if (cold_charge(t->origin, cold_descent(db, t->origin)) ? fill_need(db, t, &need) : fill_whole(db, t)) return true;
    db->load_failed = true;
    return db_error(err, "internal_error", ERR_AT_STATEMENT, "statement failed");
}

bool cold_write_keys(Db *db, Table *t, int col, const Value *keys, size_t n, DbError *err) {
    enum { MANY = 1000 };
    SourceList sl;
    Source src;
    if (!single_source(db, t->name, 0, ERR_AT_STATEMENT, &sl, &src, err)) return false;
    Expr *in = NULL;
    const bool whole = n > MANY;
    if (!whole) { /* col IN (keys) */
        Expr *e = arena_alloc(&db->stmt_arena, sizeof *e * (n + 2));
        in = &e[n];
        e[n + 1] = (Expr){.kind = EX_COLUMN, .name = arena_strndup(&db->stmt_arena, t->cols[col].name, strlen(t->cols[col].name))};
        *in = (Expr){.kind = EX_IN, .a = &e[n + 1], .args = arena_alloc(&db->stmt_arena, sizeof *in->args * (n + 1)), .nargs = (int)n};
        for (size_t i = 0; i < n; i++) {
            e[i] = (Expr){.kind = EX_LITERAL, .lit = keys[i]};
            in->args[i] = &e[i];
        }
    }
    const Expr *asked = cold_write_asked(db, t, in);
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, &sl, err);
    return bind_expr(in, &sl, err) && cold_write_rows(t, &sl, in, asked, &ctx, whole);
}

bool cold_write_ids(Db *db, Table *t, const HashMap *rowids, bool whole, DbError *err) {
    if (!t->origin || filled(t)) return true;
    int64_t *ids = arena_alloc_raw(&db->stmt_arena, sizeof *ids * (rowids->len + 1));
    size_t n = 0, it = 0;
    const HmEntry *he;
    while (hm_next(rowids, &it, &he)) memcpy(&ids[n++], he->key, sizeof *ids);
    Need need = {.ids = ids, .nids = cold_unique_ids(ids, n)};
    const bool few = !whole && table_cold(t->origin) && n < t->origin->root_rows && cold_charge(t->origin, n * cold_descent(db, t->origin));
    if (few ? fill_need(db, t, &need) : fill_whole(db, t)) return true;
    db->load_failed = true;
    return db_error(err, "internal_error", ERR_AT_STATEMENT, "statement failed");
}

uint64_t cold_delete_all(Table *t) {
    if (!t->origin || filled(t) || t->partial) return 0;
    t->cold_work = 1;
    t->partial = false;
    if (!t->autoinc) t->last_rowid = 0;
    table_log_all(t);
    table_touch(t);
    return t->root_rows;
}

typedef VEC(int64_t) RowIds;

/* The first two items of unique index ix for a new row; false:
 * the row is not in it, or equal to none (a NULL); *ok = false: an item
 * cannot be computed. */
static bool new_key(EvalCtx *ctx, const Table *t, const Index *ix, const Value *row, KeyPair *p, bool *ok) {
    Value *q = arena_alloc(ctx->arena, sizeof *q * 2);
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
        q[i] = ix->xp ? value_coll_key(ctx->arena, v, ix->xp->coll[i]) : v;
    }
    *p = ix_pair(&q[0], ix->n > 1 ? &q[1] : NULL);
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
    m = ix_pairs_sort(p, m);
    const Table *from = t->origin;
    Need need = {0};
    ColdIndex c;
    uint64_t total;
    if (!cold_index_open(db, from, ix, &c)) {
        if (c.missing) *make = *ix;
        return false;
    }
    if (!cold_index_count(&c, a, p, m, cold_index_most(db, from), &total) || !cold_index_ids(&c, a, &need)) {
        if (cold_index_old(&c)) *make = *ix;
        return false;
    }
    for (int i = 0; i < need.nids; i++) vec_push(ids, need.ids[i]);
    return true;
}

static bool any_of(const bool *changed, const int *cols, int n) {
    bool yes = !changed;
    for (int i = 0; i < n && !yes; i++) yes = changed[cols[i]];
    return yes;
}

/* The rowids of the rows that new ones (changed: these columns of theirs are
 * new; NULL: all) could collide with; false: not known. */
static bool may_meet(Db *db, Table *t, Value *const *rows, size_t n, int rowid_col, const bool *changed, RowIds *ids, Index *make) {
    Arena *a = &db->stmt_arena;
    const Table *from = t->origin;
    bool known = n < from->root_rows && table_cold(from);
    for (size_t r = 0; r < n && known; r++) { /* rowids given that may be taken (larger ones are free) */
        Value v = rowid_col >= 0 ? rows[r][rowid_col] : v_null();
        if (v.type == VT_INT && v.u.i <= from->last_rowid) vec_push(ids, v.u.i);
        else if (v.type != VT_INT && v.type != VT_NULL) known = false; /* (an error; as ever) */
        else if (v.type == VT_INT && v.u.i == INT64_MAX) known = false;
    }
    int nxp;
    const XPath *xp = xpaths_of(db, t, &nxp);
    for (size_t k = 0; k < t->keys.len && known; k++) {
        const TableKey *key = &t->keys.items[k];
        if (t->norowid && key->primary) { /* (in the order of the rows) */
            if (!any_of(changed, key->cols, key->n)) continue;
            int64_t *near = arena_alloc_raw(a, sizeof *near * 2 * (n + 1));
            const size_t m = cold_neighbours(db, t, rows, n, near);
            known = m != SIZE_MAX;
            for (size_t i = 0; known && i < m; i++) vec_push(ids, near[i]);
            continue;
        }
        bool values = key->cols[0] == t->ipk || !any_of(changed, key->cols, key->n); /* (an order by prefixes is that of BINARY: other collations have their value index) */
        for (int x = 0; x < nxp && !values; x++) values = xp[x].seq == key->seq;
        if (!values) known = equal_rows(db, a, t, &(Index){.k = key, .unique = true, .n = key->n}, rows, n, ids, make);
    }
    for (int x = 0; x < nxp && known; x++) {
        if (xp[x].unique && any_of(changed, xp[x].reads, xp[x].nreads)) known = equal_rows(db, a, t, &(Index){.xp = &xp[x], .unique = true, .n = xp[x].n}, rows, n, ids, make);
    }
    return known;
}

bool cold_update_rows(Db *db, Table *t, Value *const *rows, size_t n, const bool *changed, bool whole, DbError *err) {
    if (!t->origin || !t->partial || !n) return true;
    RowIds ids = {0};
    Index make = {0};
    const int rowid_col = t->ipk >= 0 ? (changed[t->ipk] ? t->ipk : -1) : changed[t->ncols] ? t->ncols : -1;
    bool ok = !whole && may_meet(db, t, rows, n, rowid_col, changed, &ids, &make) && cold_charge(t->origin, ids.len * cold_descent(db, t->origin));
    if (ok) {
        const Need need = {.ids = ids.items, .nids = cold_unique_ids(ids.items, ids.len)};
        ok = cold_write_more(db, t, &need);
    } else {
        ok = cold_write_complete(db, t);
        if (ok && (make.k || make.xp)) cold_make_index(db, t, &make);
    }
    vec_free(&ids);
    if (ok) return true;
    db->load_failed = true;
    return db_error(err, "internal_error", ERR_AT_STATEMENT, "statement failed");
}

bool cold_insert_rows(Db *db, Table *t, Value *const *rows, size_t n, int rowid_col, bool whole, DbError *err) {
    if (!t->origin || filled(t)) return true;
    Arena *a = &db->stmt_arena;
    const Table *from = t->origin;
    RowIds ids = {0};
    Index make = {0};
    bool ok = true;
    const bool known = !whole && may_meet(db, t, rows, n, rowid_col, NULL, &ids, &make);
    if (known) {
        /* the last row there is after OR REPLACE deleted some: the next
         * rowid is one more */
        int64_t *last = arena_alloc_raw(a, sizeof *last * (ids.len + 1));
        const size_t nlast = cold_last_rows(db, t, last, ids.len + 1);
        for (size_t i = 0; i < nlast; i++) vec_push(&ids, last[i]);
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

void cold_write_end(Db *db, Table *t, bool ok) {
    Table *was = t->origin;
    fk_tables_changed(db);
    t->origin = NULL;
    const bool whole = filled(t) && !t->partial, own = !db->in_txn || was == db->part_file || was->txn_level == txn_level(db); /* (else a snapshot has it) */
    if (whole || (db->in_txn && (ok || was == db->part_file))) {
        t->cold_work = 0;
        if (!whole) {
            t->part = t->cold = db->parts = true;
            t->part_work = was->cold_work;
        }
        if (own) table_free(was);
        db->part_file = NULL;
        return;
    }
    if (ok && !table_cold(was)) { /* (a subquery had read all its rows, as they were) */
        Table *again = table_shell(was);
        table_free(was);
        was = again;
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

void cold_write_done(Db *db, Table *t, bool ok) {
    if (ok) cold_write_settle(db, t);
    cold_write_end(db, t, ok);
}
