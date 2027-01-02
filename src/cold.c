#include "cold_cover.h"
#include "cold_int.h"

#include "aggregate.h"
#include "bigmem.h"
#include "btree.h"
#include "cold_write.h"
#include "coldhold.h"
#include "catrec.h"
#include "codec.h"
#include "colidx_file.h"
#include "colindex.h"
#include "fts_cold.h"
#include "rowmem.h"
#include "rows.h"
#include "store.h"
#include "vecscan.h"

#include <string.h>

/* Smaller tables are read at once (a covering index's row order also
 * counts for those: covering.c scan_covering). */
enum { COLD_MIN = LARGE_TABLE_ROWS, KEEP = 8, MANY = 64 };

struct ColdTable {
    Table *t;     /* the stand-in */
    uint64_t uid; /* whose */
    uint64_t busy; /* in use by the running statement since then (Db.cold_uses; 0: free) */
    bool named;    /* expressions of the running statement have names of its columns */
    Select *held;  /* the subquery that it has the rows for (coldhold.h) */
};

/* Another session is reading all of t, or making its indexes? */
static bool preparing(const Table *t) { return __atomic_load_n(&t->preparing, __ATOMIC_ACQUIRE) > 0; }

bool cold_over(const Table *t) { return !table_cold(t) && !preparing(t); }

bool cold_charge(Table *t, uint64_t rows) {
    uint64_t sum = __atomic_add_fetch(&t->cold_work, rows, __ATOMIC_RELAXED);
    return sum <= t->root_rows + 1024 || preparing(t);
}

void cold_allow(Db *db, const Table *to, uint64_t n) {
    Table *t = to->origin;
    if (!t) return;
    const uint64_t room = (n + 8) * cold_descent(db, t), used = __atomic_load_n(&t->cold_work, __ATOMIC_RELAXED);
    if (used > t->root_rows + 1024) return; /* (that was not the first one) */
    const uint64_t over = used + room > t->root_rows ? used + room - t->root_rows : 0;
    __atomic_sub_fetch(&t->cold_work, over < used ? over : used, __ATOMIC_RELAXED);
}

uint64_t cold_descent(Db *db, const Table *t) {
    uint64_t *kept = &((Table *)t)->descent;
    const uint64_t was = __atomic_load_n(kept, __ATOMIC_RELAXED);
    if (was >> 32 == t->root) return was & UINT32_MAX;
    const uint64_t now = bt_descent(db->pager, t->root);
    __atomic_store_n(kept, (uint64_t)t->root << 32 | now, __ATOMIC_RELAXED);
    return now;
}

uint64_t cold_ids_cost(Db *db, const Table *t, uint64_t n) {
    const uint64_t each = n * cold_descent(db, t);
    return each < t->root_rows ? each : t->root_rows;
}

uint64_t cold_cost(Db *db, const Table *t, const Need *need) {
    if (need->in) return 1 + (uint64_t)need->nids / 8;
    const uint64_t one = cold_descent(db, t);
    return need->ids ? ((uint64_t)(need->nids - need->near) + need->looked + 4) * one + (uint64_t)need->near * 2 : need->n + 4 * one;
}

Table *cold_source(Db *db, Table *t) {
    /* (where its tree is, a commit writes into a version that is in memory) */
    const bool cold = table_cold(t);
    if (!db->pager || (!cold && !preparing(t)) || t->root_rows < COLD_MIN || t->view_sql) return NULL;
    if (!cold && !store_pin_view(db)) return NULL;
    struct ColdTable *c = NULL;
    for (size_t i = 0; i < db->colds.len && !c; i++) {
        struct ColdTable *x = &db->colds.items[i];
        if (!x->busy && x->uid == t->uid && x->t->def_hash == t->def_hash) c = x;
    }
    if (!c && db->colds.len >= MANY) return NULL; /* (a subquery run for each row: read the table) */
    if (!c) {
        for (size_t i = 0; i < db->colds.len && !c && db->colds.len >= KEEP; i++) {
            if (!db->colds.items[i].busy && !db->colds.items[i].named) c = &db->colds.items[i];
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
    c->busy = ++db->cold_uses;
    c->named = true;
    c->held = NULL;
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
        if (f->want && !f->want[c] && d.p != d.end) dec_skip(&d); /* (its value stays NULL) */
        else f->vals[c] = stored_value(&d, &f->a, &f->to->cols[c]);
    }
    if (d.ok) rows_push(f->to, row_new_bulk(&f->bulk, f->to, f->vals, rowid));
    arena_reset(&f->a);
    return d.ok;
}

/* The rows need->ids with the columns that the index's entries tell. */
static bool rows_of_entries(Fill *f, const Need *need) {
    const EntryCols *in = need->in;
    char text[2][8];
    for (int i = 0; i < need->nids; i++) {
        for (int k = 0; k < 2; k++) {
            if (in->col[k] >= 0) f->vals[in->col[k]] = colidx_unprefix(in->p[k][i], in->aff[k], text[k]);
        }
        if (f->to->ipk >= 0) f->vals[f->to->ipk] = v_int(need->ids[i]);
        rows_push(f->to, row_new_bulk(&f->bulk, f->to, f->vals, need->ids[i]));
    }
    return true;
}

bool cold_read(Db *db, const Table *t, Table *to, const Need *need) {
    Fill f;
    cold_fill_begin(&f, to);
    f.want = need->want;
    bool ok = true;
    Need whole = *need;
    if (need->in || (need->ids && cold_ids_cost(db, t, (uint64_t)need->nids) > t->root_rows / 6 && cold_cover_ids(db, t, &whole, &f.a))) {
        ok = rows_of_entries(&f, &whole);
    } else if (need->ids) {
        ok = bt_get_each(db->pager, t->root, need->ids, (size_t)need->nids, cold_fill_row, &f);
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

/* Of the rows need->from … those that a LIMIT asks for, without those that an OFFSET leaves out (the tree
 * knows its rows by position). */
static void first_ones(Scan *sc, Need *need) {
    const uint64_t n = (uint64_t)sc->first_rows < need->n ? (uint64_t)sc->first_rows : need->n;
    if (sc->last_rows) need->from += need->n - n;
    need->n = n;
    if (sc->skip_rows <= 0) return;
    const uint64_t skip = (uint64_t)sc->skip_rows < n ? (uint64_t)sc->skip_rows : n;
    need->n -= skip;
    if (!sc->last_rows) need->from += skip;
    sc->skipped = (int64_t)skip;
}

bool cold_find_need(Scan *sc, const Table *t, const Expr *where, Need *need, bool *ok) {
    Db *db = sc->ctx->db;
    memset(need, 0, sizeof *need);
    if (!where) {
        need->ends = sc->end_rows;
        if (need->ends) return true;
        if (sc->first_rows < 0) return false;
        if (sc->order_by >= 0) return cold_by_order(sc, t, need);
        need->n = t->root_rows;
        first_ones(sc, need);
        return true;
    }
    Table *to = sc->sl->src[0].t;
    if (scan_rowid_list(sc, to, where, false, &need->ids, &need->nids)) return true;
    int64_t lo, hi;
    if (!scan_rowid_bounds(sc, to, where, &lo, &hi)) {
        return cold_by_index(sc, t, where, need) || scan_rowid_list(sc, to, where, true, &need->ids, &need->nids) ||
               cold_first_rows(sc, t, where, 0, t->root_rows, need);
    }
    if (lo > hi) return true;
    uint64_t end;
    *ok = bt_rank(db->pager, t->root, lo, false, &need->from) && bt_rank(db->pager, t->root, hi, true, &end);
    need->n = *ok && end > need->from ? end - need->from : 0;
    if (sc->first_rows >= 0 && sc->order_by < 0 && scan_rowids_alone(to, where)) {
        first_ones(sc, need);
        return true;
    }
    if (need->n > 1024) { /* (many: an index may know fewer) */
        Need other = {0};
        if (cold_by_index(sc, t, where, &other) && cold_cost(db, t, &other) < need->n) *need = other;
        else if (cold_first_rows(sc, t, where, need->from, need->n, &other)) *need = other;
    }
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
 * after the statement), if there is memory for that. A session that only
 * reads leaves that to its main one, and the statement with it. */
static bool make_index(Db *db, const Table *t) {
    uint64_t row = 0;
    if (db->hub || db->in_txn || !bt_row_bytes(db->pager, t->root, &row) || mem_full((size_t)((row + 64) * t->root_rows))) return false;
    db->need_serial |= db->reader;
    return !db->reader;
}

static bool index_missing(Scan *sc, const Table *t) { /* a vector index (or its data is too old) */
    Db *db = sc->ctx->db;
    int col;
    bool l2;
    const Expr *q;
    uint64_t seq;
    const DirEntry *e;
    const char *name, *method;
    if (!vindex_for_topk(sc, t, &col, &l2, &q, &seq, &e, &name, &method) || (e && !store_index_old(db, t, e)) || !make_index(db, t)) return false;
    db->index_built = true;
    return true;
}

bool cold_give_way(Scan *sc, int k) {
    Table *to = sc->sl->src[k].t, *t = to->origin;
    if (!store_ready(sc->ctx->db, t)) return cold_unreadable(sc);
    to->replaced = true;
    sc->sl->src[k].t = t;
    sc->skipped = 0; /* (cold_find_need: all its rows come now) */
    return true;
}

bool cold_fill(Scan *sc, const Expr *where) {
    if (sc->sl->n > 1) return cold_fill_join(sc, where);
    if (!sc->lead && (!sc->sl->n || !sc->sl->src[0].t->origin)) return true;
    if (!sc->fills) sc->fills = arena_alloc(sc->ctx->arena, sizeof *sc->fills);
    if (sc->lead) { /* (some of its first rows, for all that WHERE wants) */
        const bool only = sc->lead_only;
        sc->lead_only = true;
        const bool ok = cold_fill_join(sc, where);
        sc->lead_only = only;
        if (!ok || sc->lead || only) return ok;
    }
    Table *to = sc->sl->n ? sc->sl->src[0].t : NULL, *t = to ? to->origin : NULL;
    if (!t) return true;
    cold_stream_anew(to);
    if (to->cold_work) return true; /* (filled before: a scan run again) */
    if (cold_over(t)) return cold_give_way(sc, 0);
    Db *db = sc->ctx->db;
    Need need;
    bool ok = true;
    if (to->matched) { /* (bm25 needs the whole table's statistics) */
        if (fts_cold_fill(sc, t, to, where, &ok)) return true;
        return ok ? cold_give_way(sc, 0) : cold_unreadable(sc);
    }
    if (t->part) { /* (what the transaction changed is not in the file, nor what comes first in an index) */
        const Scan was = *sc;
        sc->first_rows = -1;
        sc->end_rows = sc->order_rowid = false;
        sc->order_by = -1;
        const bool found = where && cold_find_need(sc, t, where, &need, &ok) && ok && need.n <= t->root_rows / 4;
        sc->first_rows = was.first_rows;
        sc->end_rows = was.end_rows;
        sc->order_rowid = was.order_rowid;
        sc->order_by = was.order_by;
        if (ok && (cold_over(t) || !(found && cold_charge(t, cold_cost(db, t, &need))))) return cold_give_way(sc, 0);
        return (ok && cold_part_rows(db, t, to, &need)) || cold_unreadable(sc);
    }
    const int64_t want = where && !sc->topk_only ? scan_wanted(sc) : 0;
    if (want > 0 && cold_near(sc->ctx, &sc->sl->src[0], sc->items, where, want)) return true;
    bool known = cold_find_need(sc, t, where, &need, &ok);
    if (cold_over(t)) return cold_give_way(sc, 0);
    if (known && ok && need.n <= t->root_rows / 4 &&
        cold_charge(t, cold_cost(db, t, &need))) {
        ok = cold_read(db, t, to, &need);
    } else if (ok && (vector_search(sc, t, to, where) || (!sc->topk_only && where && want <= 0 && cold_near(sc->ctx, &sc->sl->src[0], sc->items, where, 0)))) {
        to->cold_work = 1;
    } else if (ok && sc->topk_only && ((sc->ctx->sel && sc->ctx->sel->best_only) || !index_missing(sc, t))) {
        if (db->need_serial) return cold_unreadable(sc); /* (nobody reads what it says: db_execute_read) */
        sc->topk_none = true;
    } else if (ok && (need.make.k || need.make.xp) && make_index(db, t)) {
        if (!cold_give_way(sc, 0)) return false;
        cold_make_index(db, t, &need.make); /* (stored after the statement) */
    } else if (ok && !known && where && sc->first_rows < 0 && sc->can_stream && cold_hold_wanted(sc->ctx) && cold_scanned(sc, where, 0, &need)) {
        if (db->need_serial) return cold_unreadable(sc);
        cold_charge(t, cold_cost(db, t, &need));
        ok = cold_read(db, t, to, &need); /* (the rows its subqueries are asked for: coldhold.h) */
    } else if (ok && sc->can_stream && !(known && need.ids) && cold_stream_pays(db, t) && !index_missing(sc, t)) {
        if (db->need_serial) return cold_unreadable(sc);
        to->cold_work = 1;
        to->last_rowid = t->last_rowid;
        ok = cold_stream_start(sc, t, to, known ? need.from : 0, known ? need.n : t->root_rows);
    } else if (ok) {
        index_missing(sc, t); /* (one that is too old is stored again) */
        if (db->need_serial) return cold_unreadable(sc);
        return cold_give_way(sc, 0);
    }
    return ok || cold_unreadable(sc);
}

typedef struct Share {
    EvalCtx ctx;
    Arena a;
    const Table *to;
    const Expr *own;
    Value *vals;
    size_t n, kept;
} Share;

static bool share_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Share *s = ud;
    Dec d = {data, data + len, true};
    for (int c = 0; c < s->to->ncols; c++) s->vals[c] = stored_value(&d, &s->a, &s->to->cols[c]);
    Value v;
    s->ctx.rowid = rowid;
    s->n++;
    s->kept += eval_quiet(&s->ctx, s->own, &v) && value_truth(v) == 1;
    arena_reset(&s->a);
    return d.ok;
}

double cold_share(const EvalCtx *outside, const Table *to, const Expr *own) {
    enum { PLACES = 4, EACH = 32 };
    const Table *t = to->origin;
    const Db *db = outside->db;
    Share s = {.ctx = *outside, .to = to, .own = own, .vals = arena_alloc(outside->arena, sizeof(Value) * ((size_t)to->ncols + 1))};
    arena_init(&s.a, 16 * 1024);
    s.ctx.row = s.vals;
    bool ok = !t->part;
    for (uint64_t i = 0; i < PLACES && ok; i++) ok = bt_slice(db->pager, t->root, t->root_rows / PLACES * i + t->root_rows / PLACES / 2, EACH, share_row, &s);
    arena_free(&s.a);
    return ok ? ((double)s.kept + 0.5) / (double)(s.n + 1) : 1;
}

void cold_unfill(Scan *sc) {
    for (int k = 0; k < sc->sl->n; k++) {
        Table *to = sc->sl->src[k].t;
        if (to->origin) cold_stream_end(to); /* (what is left of it would be taken for all) */
        if (!to->origin || !to->cold_work || (to->fts && sc->sl->n > 1 && to->cold_work != COLD_BEST)) continue; /* (in a join: all rows that match) */
        if (to->fts) fts_cold_end(to);
        to->cold_work = 0;
        rows_free(to);
        table_touch(to);
    }
}

static void stand_in_end(struct ColdTable *c) {
    c->busy = 0;
    c->t->origin = NULL;
    c->t->cold_work = 0;
    fts_cold_end(c->t);
    cold_stream_end(c->t);
    rows_free(c->t);
    table_touch(c->t);
}

void cold_hold_for(Db *db, const Table *to, Select *sub) {
    for (size_t i = 0; i < db->colds.len; i++) {
        if (db->colds.items[i].t == to) db->colds.items[i].held = sub;
    }
}

/* … before the statement ends. */
static void stand_in_early(struct ColdTable *c) {
    if (c->held) cold_hold_lost(c->held);
    stand_in_end(c);
}

void cold_rest(Db *db, uint64_t since) {
    for (size_t i = 0; i < db->colds.len; i++) {
        if (db->colds.items[i].busy > since) cold_stream_rest(db->colds.items[i].t);
    }
}

void cold_release(Db *db, uint64_t since) {
    for (size_t i = 0; i < db->colds.len; i++) {
        struct ColdTable *c = &db->colds.items[i];
        if (c->busy > since && !c->t->fts) stand_in_early(c);
    }
}

void cold_nest_end(Db *db, uint64_t since) {
    for (size_t i = 0; i < db->colds.len; i++) {
        struct ColdTable *c = &db->colds.items[i];
        if (c->busy <= since) continue;
        stand_in_early(c);
        c->named = false;
    }
}

void cold_end(Db *db) {
    for (size_t i = 0; i < db->colds.len; i++) {
        if (db->colds.items[i].busy) stand_in_end(&db->colds.items[i]);
        db->colds.items[i].named = false;
    }
    while (db->colds.len > KEEP) table_free(vec_pop(&db->colds).t);
}

void cold_free(Db *db) {
    for (size_t i = 0; i < db->colds.len; i++) table_free(db->colds.items[i].t);
    vec_free(&db->colds);
}
