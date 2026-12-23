#include "cold_int.h"

#include "aggregate.h"
#include "bigmem.h"
#include "btree.h"
#include "catrec.h"
#include "codec.h"
#include "colidx_file.h"
#include "colindex.h"
#include "fts_cold.h"
#include "rowmem.h"
#include "rows.h"
#include "store.h"

#include <string.h>

/* Smaller tables are read at once (a covering index's row order also
 * counts for those: covering.c scan_covering). */
enum { COLD_MIN = LARGE_TABLE_ROWS, KEEP = 8, MANY = 64 };

struct ColdTable {
    Table *t;     /* the stand-in */
    uint64_t uid; /* whose */
    bool busy;    /* in use by the running statement */
};

bool cold_charge(Table *t, uint64_t rows) {
    uint64_t sum = __atomic_add_fetch(&t->cold_work, rows, __ATOMIC_RELAXED);
    return sum <= t->root_rows + 1024;
}

/* What finding one row costs, in rows read one after the other while the
 * whole table is read: about 2 µs against 0.1 µs and 0.7 ns a byte. */
uint64_t cold_descent(Db *db, const Table *t) {
    uint64_t bytes = 0;
    bt_row_bytes(db->pager, t->root, &bytes);
    return 1 + 2000 / (100 + bytes * 7 / 10);
}

Table *cold_source(Db *db, Table *t) {
    if (!db->pager || !__atomic_load_n(&t->cold, __ATOMIC_RELAXED) || t->root_rows < COLD_MIN || t->view_sql) {
        return NULL;
    }
    struct ColdTable *c = NULL;
    for (size_t i = 0; i < db->colds.len && !c; i++) {
        struct ColdTable *x = &db->colds.items[i];
        if (!x->busy && x->uid == t->uid && x->t->def_hash == t->def_hash) c = x;
    }
    if (!c && db->colds.len >= MANY) return NULL; /* (a subquery run for each row: read the table) */
    if (!c) {
        for (size_t i = 0; i < db->colds.len && !c && db->colds.len >= KEEP; i++) {
            if (!db->colds.items[i].busy) c = &db->colds.items[i];
        }
        if (c) {
            table_free(c->t);
        } else {
            vec_push(&db->colds, ((struct ColdTable){0}));
            c = &db->colds.items[db->colds.len - 1];
        }
        c->uid = t->uid;
        c->t = table_shell(t);
        c->t->uid = c->t->root = 0; /* a table of its own, with nothing to read from the file */
        c->t->root_gen = 0;
        c->t->cold = false;
    }
    c->busy = true;
    c->t->origin = t;
    c->t->matched = c->t->replaced = false;
    return c->t;
}

void cold_fill_begin(Fill *f, Table *to) {
    *f = (Fill){.to = to};
    arena_init(&f->a, 16 * 1024);
    f->vals = xcalloc((size_t)to->ncols + 1, sizeof(Value));
}

void cold_fill_end(Fill *f) {
    row_bulk_end(&f->bulk);
    free(f->vals);
    arena_free(&f->a);
}

bool cold_fill_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Fill *f = ud;
    Dec d = {data, data + len, true};
    for (int c = 0; c < f->to->ncols; c++) {
        if (d.p < d.end) f->vals[c] = dec_value(&d, &f->a);
        else memset(&f->vals[c], 0, sizeof(Value)); /* NULL */
    }
    if (d.ok) rows_push(f->to, row_new_bulk(&f->bulk, f->to, f->vals, rowid));
    arena_reset(&f->a);
    return d.ok;
}

bool cold_read(Db *db, const Table *t, Table *to, const Need *need) {
    Fill f;
    cold_fill_begin(&f, to);
    bool ok = true;
    if (need->ids) {
        for (int i = 0; i < need->nids && ok; i++) ok = bt_get(db->pager, t->root, need->ids[i], cold_fill_row, &f);
    } else if (need->ends) {
        ok = bt_slice(db->pager, t->root, 0, 1, cold_fill_row, &f) &&
             bt_slice(db->pager, t->root, t->root_rows - 1, 1, cold_fill_row, &f);
    } else {
        ok = bt_slice(db->pager, t->root, need->from, need->n, cold_fill_row, &f);
    }
    cold_fill_end(&f);
    to->cold_work = 1; /* filled */
    table_touch(to);
    to->last_rowid = t->last_rowid;
    return ok;
}

/* ---- column indexes in the file (colidx_file.h) ---- */

static int cmp_id(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

int cold_unique_ids(int64_t *ids, size_t n) {
    if (n > 1) qsort(ids, n, sizeof *ids, cmp_id);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (!o || ids[i] != ids[o - 1]) ids[o++] = ids[i];
    }
    return (int)o;
}

/* The index of column col of t in the file, *made the generation it
 * describes; false: there is none (*missing) or it is damaged. */
static bool open_index(Db *db, const Table *t, int col, ColIdxFile *f, uint64_t *made, bool *missing) {
    const TableKey *k = colidx_of(t, col);
    const DirEntry *e = k ? store_index(db, t, k->seq) : NULL;
    *missing = k && !e;
    if (!e) return false;
    *made = e->src_gen;
    return colidx_file_open(f, db->pager, e->root, (uint64_t)e->last_rowid, col);
}

/* Rows changed since the index was stored: those in ranges (all, if
 * ranges is NULL). */
typedef struct Later {
    int col;
    const KeyRange *ranges;
    int n;
    Arena a;
    VEC(int64_t) ids;
} Later;

static bool later_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Later *l = ud;
    if (l->ranges) {
        Dec d = {data, data + len, true};
        for (int c = 0; c < l->col && d.p < d.end; c++) dec_skip(&d);
        Value v = d.p < d.end ? dec_value(&d, &l->a) : v_null();
        uint64_t p = colidx_prefix(v);
        arena_reset(&l->a);
        if (!d.ok) return false;
        int i = 0;
        while (i < l->n && (p < l->ranges[i].lo || p > l->ranges[i].hi)) i++;
        if (i == l->n) return true;
    }
    vec_push(&l->ids, rowid);
    return true;
}

/* The rows whose value in col lies in one of the ranges (and perhaps a
 * few others) by the index in the file; false: no index, or too many. */
bool cold_index_rows(Db *db, Arena *a, const Table *t, int col, const KeyRange *r, int n, Need *need, bool *missing) {
    ColIdxFile f;
    uint64_t made, total = 0, most = t->root_rows / 8 / cold_descent(db, t) + 100;
    if (!open_index(db, t, col, &f, &made, missing)) return false;
    uint64_t *from = arena_alloc_raw(a, sizeof *from * 2 * ((size_t)n + 1));
    for (int i = 0; i < n; i++) {
        if (!colidx_file_rank(&f, r[i].lo, false, 0, &from[2 * i]) || !colidx_file_rank(&f, r[i].hi, true, from[2 * i], &from[2 * i + 1])) {
            return false;
        }
        total += from[2 * i + 1] - from[2 * i];
        if (total > most) return false;
    }
    Later l = {.col = col, .ranges = r, .n = n};
    arena_init(&l.a, 4096);
    bool ok = store_changed_rows(db, t, made, (size_t)t->root_rows / 16 + 1000, later_row, &l) && l.ids.len <= most;
    if (ok) {
        int64_t *ids = arena_alloc_raw(a, sizeof *ids * ((size_t)total + l.ids.len + 1));
        size_t m = l.ids.len;
        if (m) memcpy(ids, l.ids.items, sizeof *ids * m);
        for (int i = 0; i < n && ok; i++) {
            size_t k = (size_t)(from[2 * i + 1] - from[2 * i]);
            ok = colidx_file_read(&f, from[2 * i], k, NULL, ids + m);
            m += k;
        }
        need->nids = cold_unique_ids(ids, m);
        need->ids = ids;
    }
    vec_free(&l.ids);
    arena_free(&l.a);
    return ok;
}

static bool in_ids(const int64_t *v, size_t n, int64_t x) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (v[mid] < x) lo = mid + 1;
        else hi = mid;
    }
    return lo < n && v[lo] == x;
}

static bool seen_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)rowid, (void)data, (void)len;
    *(bool *)ud = true;
    return true;
}

/* The first (last) k rows in the order of an indexed column, with all that
 * share the last one's prefix, and every row changed since the index was
 * stored. */
static bool first_by_index(Scan *sc, const Table *t, Need *need, bool *missing) {
    enum { BATCH = 64 };
    Db *db = sc->ctx->db;
    ColIdxFile f;
    uint64_t made, k = (uint64_t)sc->first_rows, most = t->root_rows / 8 / cold_descent(db, t) + 100;
    if (!open_index(db, t, sc->order_by, &f, &made, missing) || k > most) return false;
    Later l = {.col = sc->order_by};
    arena_init(&l.a, 4096);
    bool ok = store_changed_rows(db, t, made, (size_t)most, later_row, &l);
    VEC(int64_t) ids = {0};
    uint64_t pfx[BATCH], last = 0, got = 0;
    int64_t rid[BATCH];
    bool more = k > 0;
    for (uint64_t at = 0; ok && more && at < f.n;) {
        size_t n = f.n - at < BATCH ? (size_t)(f.n - at) : BATCH;
        uint64_t from = sc->last_rows ? f.n - at - n : at;
        ok = colidx_file_read(&f, from, n, pfx, rid);
        for (size_t j = 0; j < n && ok && more; j++) {
            size_t i = sc->last_rows ? n - 1 - j : j;
            if (got >= k && pfx[i] != last) {
                more = false;
                break;
            }
            last = pfx[i];
            if (l.ids.len && in_ids(l.ids.items, l.ids.len, rid[i])) continue;
            bool there = false; /* (it may have been deleted) */
            ok = bt_get(db->pager, t->root, rid[i], seen_row, &there) && ids.len < most * 2;
            if (!there) continue;
            vec_push(&ids, rid[i]);
            got++;
        }
        at += n;
    }
    if (ok) {
        int64_t *all = arena_alloc_raw(sc->ctx->arena, sizeof *all * (ids.len + l.ids.len + 1));
        if (ids.len) memcpy(all, ids.items, sizeof *all * ids.len);
        if (l.ids.len) memcpy(all + ids.len, l.ids.items, sizeof *all * l.ids.len);
        need->nids = cold_unique_ids(all, ids.len + l.ids.len);
        need->ids = all;
    }
    vec_free(&ids);
    vec_free(&l.ids);
    arena_free(&l.a);
    return ok;
}

bool cold_find_need(Scan *sc, const Table *t, const Expr *where, Need *need, bool *ok) {
    Db *db = sc->ctx->db;
    memset(need, 0, sizeof *need);
    need->col = -1;
    if (!where) {
        need->ends = sc->end_rows;
        if (need->ends) return true;
        if (sc->first_rows < 0) return false;
        if (sc->order_by >= 0) {
            bool missing;
            if (first_by_index(sc, t, need, &missing)) return true;
            if (missing) need->col = sc->order_by;
            return false;
        }
        need->n = (uint64_t)sc->first_rows < t->root_rows ? (uint64_t)sc->first_rows : t->root_rows;
        need->from = sc->last_rows ? t->root_rows - need->n : 0;
        return true;
    }
    if (scan_rowid_list(sc, sc->sl->src[0].t, where, &need->ids, &need->nids)) return true;
    int64_t lo, hi;
    if (!scan_rowid_bounds(sc, sc->sl->src[0].t, where, &lo, &hi)) {
        const KeyRange *r;
        int col, n;
        bool missing;
        if (!scan_index_need(sc, sc->sl->src[0].t, where, &col, &r, &n)) return false;
        if (cold_index_rows(db, sc->ctx->arena, t, col, r, n, need, &missing)) return true;
        if (missing) need->col = col;
        return false;
    }
    if (lo > hi) return true;
    uint64_t end;
    *ok = bt_rank(db->pager, t->root, lo, false, &need->from) && bt_rank(db->pager, t->root, hi, true, &end);
    need->n = *ok && end > need->from ? end - need->from : 0;
    return true;
}

bool cold_unreadable(Scan *sc) {
    ((Db *)sc->ctx->db)->load_failed = true;
    return db_error(sc->ctx->err, "internal_error", ERR_AT_STATEMENT, "statement failed");
}

/* The k nearest rows through the index in the file. */
static bool vector_search(Scan *sc, Table *t, Table *to, const Expr *where) {
    if (!sc->topk_e || !cold_charge(t, 0)) return false;
    bool ok = vindex_cold_topk(sc, t, to, where);
    cold_charge(t, sc->rows_read * cold_descent(sc->ctx->db, t));
    return ok;
}

/* An index whose data is not in the file yet would answer the query: the
 * table is read and the index made, once, for all later ones (it is stored
 * after the statement), if there is memory for that. */
static bool make_index(const Db *db, const Table *t) {
    uint64_t row = 0;
    return !db->hub && !db->in_txn && bt_row_bytes(db->pager, t->root, &row) &&
           !mem_full((size_t)((row + 64) * t->root_rows));
}

static bool index_missing(Scan *sc, const Table *t) { /* a vector index */
    const Db *db = sc->ctx->db;
    int col;
    bool l2;
    const Expr *q;
    uint64_t seq;
    const DirEntry *e;
    const char *name, *method;
    return vindex_for_topk(sc, t, &col, &l2, &q, &seq, &e, &name, &method) && !e && make_index(db, t);
}

bool cold_give_way(Scan *sc, int k) {
    Table *to = sc->sl->src[k].t, *t = to->origin;
    if (!store_ready(sc->ctx->db, t)) return cold_unreadable(sc);
    to->replaced = true;
    sc->sl->src[k].t = t;
    return true;
}

bool cold_fill(Scan *sc, const Expr *where) {
    if (sc->sl->n > 1) return cold_fill_join(sc, where);
    Table *to = sc->sl->n ? sc->sl->src[0].t : NULL, *t = to ? to->origin : NULL;
    if (!t || to->cold_work) return true; /* (filled before: a scan run again) */
    Db *db = sc->ctx->db;
    Need need;
    bool ok = true;
    if (to->matched) { /* (bm25 needs the whole table's statistics) */
        if (fts_cold_fill(sc, 0, t, to, where, &ok)) return true;
        return ok ? cold_give_way(sc, 0) : cold_unreadable(sc);
    }
    bool known = cold_find_need(sc, t, where, &need, &ok);
    if (known && ok && need.n <= t->root_rows / 4 &&
        cold_charge(t, need.ids ? (uint64_t)need.nids * cold_descent(db, t) : need.n + 2 * cold_descent(db, t))) {
        ok = cold_read(db, t, to, &need);
    } else if (ok && vector_search(sc, t, to, where)) {
        to->cold_work = 1;
    } else if (ok && need.col >= 0 && make_index(db, t)) {
        if (!cold_give_way(sc, 0)) return false;
        colidx_build_now(t, need.col); /* (stored after the statement) */
    } else if (ok && sc->can_stream && !(known && need.ids) && cold_stream_pays(db, t) && !index_missing(sc, t)) {
        to->cold_work = 1;
        to->last_rowid = t->last_rowid;
        ok = cold_stream_start(sc, t, to, known ? need.from : 0, known ? need.n : t->root_rows);
    } else if (ok) {
        return cold_give_way(sc, 0);
    }
    return ok || cold_unreadable(sc);
}

void cold_unfill(Scan *sc) {
    for (int k = 0; k < sc->sl->n; k++) {
        Table *to = sc->sl->src[k].t;
        if (!to->origin || !to->cold_work || to->fts || to->stream) continue;
        to->cold_work = 0;
        rows_free(to);
        table_touch(to);
    }
}

void cold_end(Db *db) {
    for (size_t i = 0; i < db->colds.len; i++) {
        struct ColdTable *c = &db->colds.items[i];
        if (!c->busy) continue;
        c->busy = false;
        c->t->origin = NULL;
        c->t->cold_work = 0;
        fts_cold_end(c->t);
        cold_stream_end(c->t);
        rows_free(c->t);
        table_touch(c->t);
    }
    while (db->colds.len > KEEP) table_free(vec_pop(&db->colds).t);
}

void cold_free(Db *db) {
    for (size_t i = 0; i < db->colds.len; i++) table_free(db->colds.items[i].t);
    vec_free(&db->colds);
}
