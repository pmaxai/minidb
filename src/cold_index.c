/* Which rows of a table in the file an index stored there finds
 * (colidx_file.h): by the prefixes of its first two items, so a few rows
 * too many. */
#include "cold_int.h"

#include <stdlib.h>
#include <string.h>

#include "btree.h"
#include "catrec.h"
#include "codec.h"
#include "colidx_file.h"
#include "colindex.h"
#include "labels.h"
#include "store.h"

int cold_unique_ids(int64_t *ids, size_t n) {
    ints_sort(ids, n);
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        if (!o || ids[i] != ids[o - 1]) ids[o++] = ids[i];
    }
    return (int)o;
}

bool cold_index_open(Db *db, const Table *t, const Index *ix, ColdIndex *c) {
    memset(c, 0, sizeof *c);
    c->db = db;
    c->t = t;
    c->k = ix->k;
    c->xp = ix->xp;
    c->col = ix->k ? ix->k->cols[0] : -1;
    c->missing = true;
    const DirEntry *e = store_index(db, t, ix->k ? ix->k->seq : VALUES_SEQ | ix->xp->seq);
    if (!e) return false;
    c->missing = false;
    c->made = e->src_gen;
    if (!colidx_file_open(&c->f, db->pager, e->root, (uint64_t)e->last_rowid, ix->k ? c->col : COLIDX_VALUES)) return false;
    c->pairs = c->f.flags & CF_WHOLE;
    return true;
}

bool cold_index_old(const ColdIndex *c) {
    const DirEntry *e = store_index(c->db, c->t, c->k ? c->k->seq : VALUES_SEQ | c->xp->seq);
    return e && store_index_old(c->db, c->t, e);
}

uint64_t cold_index_most(Db *db, const Table *t) { return bt_worth(cold_descent(db, t), t->root_rows); }

bool cold_index_count(ColdIndex *c, Arena *a, const KeyPair *p, int n, uint64_t most, uint64_t *total) {
    c->run = arena_alloc_raw(a, sizeof *c->run * 2 * ((size_t)n + 1));
    c->p = p;
    c->n = n;
    *total = 0;
    ColdLook l;
    cold_look_begin(&l, c);
    bool ok = true;
    for (int i = 0; i < n && ok; i++) {
        uint64_t *r = &c->run[2 * i];
        ok = cold_entries(&l, &p[i], &r[0], &r[1]);
        if (!ok) *total = 0;
        else if (i && r[0] == r[-2] && r[1] == r[-1]) r[0] = r[1]; /* (values that share a prefix: the rows once) */
        else *total += r[1] - r[0];
        ok = ok && *total <= most;
    }
    cold_look_end(&l);
    c->total = *total;
    return ok;
}

/* Rows changed since the index was stored: those whose first column is in
 * one of the pairs (all, if there are none, or for values of expressions). */
typedef struct Later {
    const Table *t;
    int col;
    const KeyPair *p;
    int n;
    const Value *end; /* not NULL: only those whose column (rowid: -1) does not lie behind it in the order wanted */
    int by, coll;
    int64_t last;     /* … nor, if ties go by the rowid (tied), equal to it but with a rowid behind this one */
    bool tied;
    ColdLook *look; /* … by is ORDER_ITEM: this tells the item's value */
    int item;
    bool back;
    Arena a;
    VEC(int64_t) ids;
} Later;

/* Does the row lie behind l->end? */
static bool behind(Later *l, int64_t rowid, const uint8_t *data, uint32_t len, bool *ok) {
    Value v = v_int(rowid);
    if (l->look) {
        *ok = cold_look_item(l->look, l->item, rowid, data, len, &v);
    } else if (l->by >= 0) {
        Dec d = {data, data + len, true};
        for (int c = 0; c < l->by && d.p < d.end; c++) dec_skip(&d);
        v = stored_value(&d, &l->a, &l->t->cols[l->by]);
        *ok = d.ok;
    }
    const int cmp = !*ok ? 0 : value_compare(l->look ? v : value_coll_key(&l->a, v, l->coll), *l->end);
    arena_reset(&l->a);
    if (*ok && !cmp && l->tied) return l->back ? rowid < l->last : rowid > l->last;
    return l->back ? cmp < 0 : cmp > 0;
}

static bool later_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Later *l = ud;
    bool ok = true;
    if (l->end && behind(l, rowid, data, len, &ok)) return true;
    if (!ok) return false;
    if (l->p && l->col >= 0) {
        Dec d = {data, data + len, true};
        for (int c = 0; c < l->col && d.p < d.end; c++) dec_skip(&d);
        const Value v = stored_value(&d, &l->a, &l->t->cols[l->col]);
        const uint64_t p = colidx_prefix(v);
        arena_reset(&l->a);
        if (!d.ok) return false;
        int i = 0;
        while (i < l->n && (p < l->p[i].lo0 || p > l->p[i].hi0)) i++;
        if (i == l->n) return true;
    }
    vec_push(&l->ids, rowid);
    return true;
}

static bool changed_since(const ColdIndex *c, uint64_t most, Later *l) {
    l->t = c->t;
    l->col = c->col;
    l->p = c->p;
    l->n = c->n;
    arena_init(&l->a, 4096);
    const bool ok = store_changed_rows(c->db, c->t, c->made, store_index_age(c->t->root_rows), later_row, l) && l->ids.len <= most;
    arena_free(&l->a);
    return ok;
}

bool cold_index_ids(const ColdIndex *c, Arena *a, Need *need) {
    Later l = {0};
    bool ok = changed_since(c, cold_index_most(c->db, c->t), &l);
    if (ok) {
        int64_t *ids = arena_alloc_raw(a, sizeof *ids * ((size_t)c->total + l.ids.len + 1));
        size_t m = l.ids.len;
        if (m) memcpy(ids, l.ids.items, sizeof *ids * m);
        for (int i = 0; i < c->n && ok; i++) {
            const size_t k = (size_t)(c->run[2 * i + 1] - c->run[2 * i]);
            ok = colidx_file_read(&c->f, c->run[2 * i], k, NULL, NULL, ids + m);
            m += k;
        }
        need->nids = cold_unique_ids(ids, m);
        need->ids = ids;
        need->looked = c->looked;
        need->near = 0;
        const int64_t close = c->t->norowid ? 16 * LABELS_APART : 16;
        for (int i = 1; i < need->nids; i++) need->near += ids[i] - ids[i - 1] <= close;
    }
    vec_free(&l.ids);
    return ok;
}

/* Are the rows with the value of the k-th entry of [from, to), or of the k-th last one (back), more than most? */
static bool wide(const ColdIndex *c, uint64_t from, uint64_t to, uint64_t k, bool back, uint64_t most) {
    uint64_t p, end;
    int64_t id;
    if (c->tied || !k || k > to - from) return false;
    if (!colidx_file_read(&c->f, back ? to - k : from + k - 1, 1, &p, NULL, &id)) return true;
    if (p >> 61 > 1 && (p & 31) > 7) return false; /* (the start of a longer text: some have other values) */
    if (!colidx_file_rank(&c->f, p, !back, 0, &end)) return true;
    return back ? end < to && to - end > most : end > from && end - from > most;
}

bool cold_index_first(ColdIndex *c, Arena *a, uint64_t from, uint64_t to, int i, uint64_t k, bool back, Need *need) {
    enum { BATCH = 64 };
    const uint64_t most = cold_index_most(c->db, c->t);
    Later l = {0};
    if (k > most || (i > 0 && !c->one)) return false;
    if (!i && wide(c, from, to, k, back, most)) return false;
    bool ok = true;
    ColdLook look;
    cold_look_begin(&look, c);
    VEC(int64_t) ids = {0};
    const bool two = i > 0 && c->f.flags & CF_TWO; /* (older files lack those prefixes) */
    uint64_t pfx[BATCH] = {0}, last = 0, got = 0;
    int64_t rid[BATCH];
    Value lastv;
    bool more = k > 0;
    for (uint64_t at = 0; ok && more && at < to - from;) {
        const size_t n = to - from - at < BATCH ? (size_t)(to - from - at) : BATCH;
        ok = colidx_file_read(&c->f, back ? to - at - n : from + at, n, i > 0 ? NULL : pfx, two ? pfx : NULL, rid);
        for (size_t j = 0; j < n && ok && more; j++) {
            const size_t e = back ? n - 1 - j : j;
            more = got < k || (i >= 0 && !c->tied && pfx[e] == last);
            if (!more) break;
            look.from = look.n = 0;
            if (i >= 0 && got + 1 >= k) { /* (the last one's value is needed) */
                look.from = i;
                look.n = i + 1;
                look.v[i] = &lastv;
            }
            look.keep = got + 1 == k ? &lastv : NULL;
            look.keep_in = a;
            ok = cold_look(&look, rid[e]) && ids.len < most * 2;
            if (!ok || !look.found) continue; /* (deleted or changed) */
            if (got >= k && look.cmp) more = false;
            if (!more) break;
            last = pfx[e];
            vec_push(&ids, rid[e]);
            got++;
        }
        at += n;
    }
    cold_look_end(&look);
    if (ok && got >= k && k) {
        l.by = i < 0 ? -1 : c->k ? c->k->cols[i] : c->xp->e[i]->kind == EX_COLUMN ? c->xp->e[i]->col : ORDER_ITEM;
        l.coll = i < 0 ? 0 : c->k ? key_coll(c->t, c->k, i) : c->xp->coll[i];
        l.back = back;
        l.tied = c->tied;
        l.last = ids.items[ids.len - 1];
        if (i < 0) lastv = v_int(ids.items[ids.len - 1]);
        l.end = &lastv;
        if (l.by == ORDER_ITEM) {
            cold_look_begin(&look, c);
            l.look = &look;
            l.item = i;
        }
    }
    ok = ok && changed_since(c, most, &l);
    if (l.look) cold_look_end(&look);
    if (ok) {
        int64_t *all = arena_alloc_raw(a, sizeof *all * (ids.len + l.ids.len + 1));
        if (ids.len) memcpy(all, ids.items, sizeof *all * ids.len);
        if (l.ids.len) memcpy(all + ids.len, l.ids.items, sizeof *all * l.ids.len);
        need->nids = cold_unique_ids(all, ids.len + l.ids.len);
        need->ids = all;
        need->part = got >= k;
        need->looked = c->looked;
    }
    vec_free(&ids);
    vec_free(&l.ids);
    return ok;
}

/* ---- which index, for a query of one table ---- */

/* Do the pairs (ix_pairs: of an index's first two items) say all that p's
 * conditions do? Not of a third item, nor of the rowid. */
static bool pairs_tell(const Pick *p) { return p->n + p->range <= 2 && p->n + p->range <= p->ix.n; }

/* Is item i of ix what the scan's order is by? */
static bool orders(const Scan *sc, const Table *t, const Index *ix, int i) {
    if (ix->k) return ix->k->cols[i] == sc->order_by && !sc->order_coll && !key_coll(t, ix->k, i);
    const Expr *e = ix->xp->e[i];
    if (ix->xp->coll[i] != sc->order_coll) return false;
    return sc->order_by == ORDER_ITEM ? xpath_same(sc->order_e, e, 0) : e->kind == EX_COLUMN && e->col == sc->order_by;
}

/* ORDER BY … LIMIT by the item that is not fixed, or by the rowid if all
 * are: only the first rows of the pick's run matter, if WHERE lets all of
 * the run through. */
static bool first_of_run(const Scan *sc, ColdIndex *c, const Terms *ts, const Pick *p, Need *need) {
    const bool rowid = sc->order_rowid && p->n == p->ix.n;
    const int i = p->n;
    if (sc->first_rows < 0 || !ts->all || p->in >= 0 || c->n != 1 || p->used != (1u << ts->n) - 1 || !pairs_tell(p) || !c->exact || (i && !c->one)) return false;
    if (!rowid && (sc->order_by < 0 || i > 1 || i >= p->ix.n || !orders(sc, c->t, &p->ix, i))) return false;
    if (rowid && i > 2) return false;
    for (int j = 0; j < ts->n; j++) {
        if (p->on_items >> j & 1 && !ts->t[j].exact) return false;
    }
    uint64_t from = c->run[0];
    if (sc->order_nulls && !(i ? c->f.flags & CF_TWO && colidx_file_rank2(&c->f, from, c->run[1], 0, true, &from) : colidx_file_rank(&c->f, 0, true, 0, &from))) return false;
    if (from < c->run[0]) from = c->run[0];
    c->tied = sc->order_ties && p->ix.n == i + 1;
    return cold_index_first(c, sc->ctx->arena, from, c->run[1], rowid ? -1 : i, (uint64_t)sc->first_rows, sc->last_rows, need) && need->nids;
}

/* ---- the first rows that pass ---- */

/* No subquery in e (nor anything else that could read a table). */
bool cold_plain(const Expr *e) {
    if (!e) return true;
    if (e->sub || e->win || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->kind == EX_MATCH) return false;
    if (!cold_plain(e->a) || !cold_plain(e->b) || !cold_plain(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!cold_plain(e->args[i])) return false;
    }
    return true;
}

/* … but for x IN (SELECT …) that has the same values for all rows: a row is
 * looked up in their set, no table read. *lists: there are such. */
static bool passable(const Expr *e, bool *lists) {
    if (!e) return true;
    if (e->kind == EX_IN && e->sub && !e->rown) {
        *lists = *lists || !e->sub->cached;
        return narrow_sub_fixed(e->sub) && cold_plain(e->a);
    }
    if (e->kind != EX_BINARY || (e->op != OP_AND && e->op != OP_OR)) return cold_plain(e);
    return passable(e->a, lists) && passable(e->b, lists);
}

/* Reads those values. An error is left to whoever tests a row of the scan. */
static bool lists_read(EvalCtx *ctx, const Expr *e) {
    if (e->kind == EX_BINARY && (e->op == OP_AND || e->op == OP_OR)) return lists_read(ctx, e->a) && lists_read(ctx, e->b);
    if (e->kind != EX_IN || !e->sub) return true;
    const Value *vals;
    narrow_set(ctx, e, &vals);
    return e->sub->cached;
}

/* The AND terms of e without such lists; NULL: none. */
static const Expr *without_lists(Arena *a, const Expr *e) {
    if (e->kind != EX_BINARY || e->op != OP_AND) return cold_plain(e) ? e : NULL;
    const Expr *l = without_lists(a, e->a), *r = without_lists(a, e->b);
    if (!l || !r) return l ? l : r;
    Expr *both = arena_alloc(a, sizeof *both);
    *both = *e;
    both->a = (Expr *)l;
    both->b = (Expr *)r;
    return both;
}

typedef struct Passing {
    const Table *t;
    const Expr *where; /* (NULL: all rows) */
    const Expr *whole; /* … that, with lists that are read once a row passes its other terms; else NULL */
    EvalCtx ctx;
    DbError err;
    Arena a;
    Value *vals;
    bool *reads; /* the columns that WHERE or the next one is about */
    int value;  /* only rows with a value in this column count (min(); -1: all) */
    const Expr *item; /* … or of this expression */
    VEC(int64_t) ids; /* rows that do */
} Passing;

static void columns_in(const Expr *e, bool *reads, int ncols) {
    if (!e || e->konst) return;
    if (e->kind == EX_COLUMN && e->col >= 0 && e->col < ncols) reads[e->col] = true;
    columns_in(e->a, reads, ncols);
    columns_in(e->b, reads, ncols);
    columns_in(e->c, reads, ncols);
    for (int i = 0; i < e->nargs; i++) columns_in(e->args[i], reads, ncols);
}

static void passing_begin(Passing *p, Scan *sc, const Table *t, const Expr *where) {
    const bool item = sc->order_nulls && sc->order_by == ORDER_ITEM;
    *p = (Passing){.t = t, .where = where, .value = sc->order_nulls && !item ? sc->order_by : -1, .item = item ? sc->order_e : NULL, .vals = xcalloc((size_t)t->ncols + 1, sizeof(Value)),
                   .reads = xcalloc((size_t)t->ncols + 1, sizeof(bool))};
    columns_in(where, p->reads, t->ncols);
    bool lists = false;
    if (passable(where, &lists) && lists) {
        p->whole = where;
        p->where = without_lists(sc->ctx->arena, where);
    }
    if (p->value >= 0) p->reads[p->value] = true;
    if (item) columns_in(p->item, p->reads, t->ncols);
    eval_ctx_for(&p->ctx, sc->ctx->db, NULL, &p->err);
    arena_init(&p->a, 4096);
    eval_borrow(&p->ctx, &p->a);
}

/* Rows passed, but for the lists: those are read now, and the same rows are to be
 * tested again. *ok = false: they cannot be. */
static bool passing_again(Passing *p, Scan *sc, bool *ok) {
    if (!p->whole || !p->ids.len) return false;
    if (!lists_read(sc->ctx, p->whole)) return *ok = false;
    p->where = p->whole;
    p->whole = NULL;
    p->ids.len = 0;
    return true;
}

/* found: they are what the scan needs. */
static void passing_end(Passing *p, Scan *sc, bool found, Need *need) {
    if (found) {
        int64_t *ids = arena_alloc_raw(sc->ctx->arena, sizeof *ids * (p->ids.len + 1));
        if (p->ids.len) memcpy(ids, p->ids.items, sizeof *ids * p->ids.len);
        need->ids = ids;
        need->nids = cold_unique_ids(ids, p->ids.len);
    }
    vec_free(&p->ids);
    arena_free(&p->a);
    free(p->vals);
    free(p->reads);
}

static bool passes(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Passing *p = ud;
    Dec d = {data, data + len, true};
    for (int c = 0; c < p->t->ncols; c++) {
        if (p->reads[c] || d.p == d.end) p->vals[c] = stored_value(&d, &p->a, &p->t->cols[c]);
        else dec_pass(&d);
    }
    if (p->t->ipk >= 0) p->vals[p->t->ipk] = v_int(rowid);
    p->ctx.row = p->vals;
    p->ctx.rowid = rowid;
    Value v = v_int(1);
    bool ok = d.ok && (!p->where || eval_expr(&p->ctx, p->where, &v));
    if (ok && value_truth(v) == 1 && (p->value < 0 || p->vals[p->value].type != VT_NULL)) {
        ok = !p->item || eval_expr(&p->ctx, p->item, &v);
        if (ok && !(p->item && v.type == VT_NULL)) vec_push(&p->ids, rowid);
    }
    arena_reset(&p->a);
    return ok;
}

/* The entries [from, to) of c are in the order the scan wants (by item i),
 * and WHERE lets some of their rows through: those among so many of the first
 * ones that they are enough. False: there are too few among as many as are
 * worth it. */
static bool first_passing(Scan *sc, ColdIndex *c, const Expr *where, uint64_t from, uint64_t to, int i, Need *need) {
    const uint64_t k = (uint64_t)sc->first_rows, most = cold_index_most(c->db, c->t) / 2;
    Passing p;
    passing_begin(&p, sc, c->t, where);
    bool found = false;
    uint64_t looked = 0;
    Need was = {0}; /* (tested in the round before) */
    for (uint64_t m = k < 16 ? 64 : 4 * k; k && !found && m <= most; m *= 4) {
        Need x = {0};
        if (!cold_index_first(c, sc->ctx->arena, from, to, i, m, sc->last_rows, &x) || !x.nids || (uint64_t)x.nids > most) break;
        int64_t *new = arena_alloc_raw(sc->ctx->arena, sizeof *new * (size_t)x.nids);
        size_t nnew = 0;
        for (int j = 0, w = 0; j < x.nids; j++) { /* (both ascending) */
            while (w < was.nids && was.ids[w] < x.ids[j]) w++;
            if (w == was.nids || was.ids[w] != x.ids[j]) new[nnew++] = x.ids[j];
        }
        bool ok = bt_get_each(c->db->pager, c->t->root, new, nnew, passes, &p);
        looked += nnew;
        if (ok && passing_again(&p, sc, &ok)) ok = bt_get_each(c->db->pager, c->t->root, new, nnew, passes, &p); /* (none of the rounds before had one) */
        if (!ok) break;
        found = p.ids.len >= k || !x.part;
        if (found) *need = (Need){.part = x.part, .looked = c->looked + looked};
        was = x;
    }
    passing_end(&p, sc, found, need);
    return found;
}

/* The same in the order of the rowids, among the rows [from, from + n). */
bool cold_first_rows(Scan *sc, const Table *t, const Expr *where, uint64_t from, uint64_t n, Need *need) {
    bool lists = false;
    if (sc->first_rows <= 0 || !sc->order_rowid || !passable(where, &lists)) return false;
    const uint64_t k = (uint64_t)sc->first_rows, most = t->root_rows / 8;
    Passing p;
    passing_begin(&p, sc, t, where);
    uint64_t done = 0;
    bool ok = true, found = false;
    for (uint64_t m = 4 * k + 64; ok && !found && done < n && done < most; m *= 4) {
        const uint64_t take = m < n - done ? m : n - done;
        const uint64_t at = sc->last_rows ? from + n - done - take : from + done;
        Pager *pager = ((Db *)sc->ctx->db)->pager;
        ok = bt_slice(pager, t->root, at, take, passes, &p);
        if (ok && passing_again(&p, sc, &ok)) ok = bt_slice(pager, t->root, at, take, passes, &p);
        done += take;
        found = ok && (p.ids.len >= k || done == n);
    }
    if (found) *need = (Need){.part = done < n, .looked = done / 8};
    passing_end(&p, sc, found, need);
    return found;
}

/* ORDER BY … LIMIT along an index when WHERE says more than that. */
static bool passing_by_order(Scan *sc, const Table *t, const Expr *where, const Terms *ts, const Pick *p, int n, Need *need) {
    Db *db = sc->ctx->db;
    Table *to = sc->sl->src[0].t;
    bool lists = false;
    if (sc->first_rows <= 0 || sc->order_by < 0 || !passable(where, &lists)) return false;
    for (int j = 0; j < n; j++) { /* in a part of an index */
        const int i = p[j].n;
        if ((!p[j].ix.k && !p[j].ix.xp) || p[j].ix.automatic || p[j].in >= 0 || i > 1 || i >= p[j].ix.n || !orders(sc, t, &p[j].ix, i)) continue;
        KeyPair *pairs;
        int np;
        ColdIndex c;
        uint64_t total;
        if (!ix_pairs(sc, to, (Terms *)ts, &p[j], &pairs, &np) || np != 1 || !cold_index_open(db, t, &p[j].ix, &c)) continue;
        c.exactly = true;
        c.tied = sc->order_ties && p[j].ix.n == i + 1;
        cold_index_count(&c, sc->ctx->arena, pairs, np, UINT64_MAX, &total);
        if (total && (!i || c.one) && first_passing(sc, &c, where, c.run[0], c.run[1], i, need)) return true;
    }
    int nxp;
    const XPath *xp = xpaths_of(db, to, &nxp);
    Index ix;
    for (size_t j = 0; ix_at(to, xp, nxp, j, &ix); j++) { /* along a whole one */
        ColdIndex c;
        if (ix.automatic || (ix.xp && ix.xp->where) || !orders(sc, t, &ix, 0) || !cold_index_open(db, t, &ix, &c)) continue;
        c.p = NULL;
        c.tied = sc->order_ties && ix.n == 1;
        if (first_passing(sc, &c, where, 0, c.f.n, 0, need)) return true;
        if (!need->make.k && !need->make.xp && cold_index_old(&c)) need->make = ix;
        return false;
    }
    return false;
}

bool cold_order_wide(Scan *sc, const Table *t, int64_t values) {
    Table *to = sc->sl->src[0].t;
    int nxp;
    const XPath *xp = xpaths_of(sc->ctx->db, to, &nxp);
    Index ix;
    for (size_t i = 0; ix_at(to, xp, nxp, i, &ix); i++) {
        ColdIndex c;
        if (ix.automatic || (ix.xp && ix.xp->where) || !orders(sc, t, &ix, 0) || !cold_index_open(sc->ctx->db, t, &ix, &c)) continue;
        c.tied = sc->order_ties && ix.n == 1;
        return wide(&c, 0, c.f.n, (uint64_t)sc->first_rows, sc->last_rows, cold_index_most(c.db, t) / (uint64_t)values);
    }
    return false;
}

bool cold_by_order(Scan *sc, const Table *t, Need *need) {
    Table *to = sc->sl->src[0].t;
    int nxp;
    const XPath *xp = xpaths_of(sc->ctx->db, to, &nxp);
    Index ix;
    for (size_t i = 0; ix_at(to, xp, nxp, i, &ix); i++) {
        if (ix.automatic || (ix.xp && ix.xp->where) || !orders(sc, t, &ix, 0)) continue;
        ColdIndex c;
        uint64_t from = 0;
        if (cold_index_open(sc->ctx->db, t, &ix, &c)) {
            if (sc->order_nulls && !colidx_file_rank(&c.f, 0, true, 0, &from)) return false;
            c.tied = sc->order_ties && ix.n == 1;
            if (cold_index_first(&c, sc->ctx->arena, from, c.f.n, 0, (uint64_t)sc->first_rows, sc->last_rows, need)) return need->nids > 0;
            if (cold_index_old(&c)) need->make = ix;
            return false;
        }
        if (c.missing && !need->make.k && !need->make.xp) need->make = ix;
    }
    return false;
}

/* x IS NOT NULL is a range without its ends here (in memory it is none, as
 * for SQLite: the order of rows would show it). */
static void not_null_terms(Terms *ts, const Table *t, bool exprs) {
    for (int i = 0; i < ts->n; i++) {
        Term *x = &ts->t[i];
        const Expr *w = x->w;
        if (x->e || w->kind != EX_BINARY || w->op != OP_ISNOT || w->b->kind != EX_LITERAL || w->b->lit.type != VT_NULL) continue;
        if (!ix_own_side(w->a, t, exprs, x) || x->col == ROWID) x->e = NULL;
        else x->how = T_RANGE, x->ready = x->exact = true;
    }
}

typedef struct EntryAt {
    int64_t id;
    size_t at;
} EntryAt;

static int cmp_entry(const void *a, const void *b) {
    const int64_t x = ((const EntryAt *)a)->id, y = ((const EntryAt *)b)->id;
    return (x > y) - (x < y);
}

/* The entries in the order of their rowids, as a table's rows come. */
static void by_rowid(Arena *a, int64_t *ids, EntryCols *in, size_t m) {
    EntryAt *e = arena_alloc_raw(a, sizeof *e * m);
    for (size_t i = 0; i < m; i++) e[i] = (EntryAt){ids[i], i};
    qsort(e, m, sizeof *e, cmp_entry);
    for (size_t i = 0; i < m; i++) ids[i] = e[i].id;
    for (int k = 0; k < 2; k++) {
        if (!in->p[k]) continue;
        uint64_t *p = arena_alloc_raw(a, sizeof *p * m);
        for (size_t i = 0; i < m; i++) p[i] = in->p[k][e[i].at];
        in->p[k] = p;
    }
}

bool cold_from_entries(Scan *sc, int src, const Table *t, const ColdIndex *c, Need *need) {
    enum { MOST = 1 << 16 };
    if (!sc->can_cover || !c->k || c->made < t->root_gen || c->f.n != t->root_rows || c->total > MOST || !sc->ctx->sel) return false;
    Arena *a = sc->ctx->arena;
    EntryCols *in = arena_alloc(a, sizeof *in);
    const int width = sc->sl->n == 1 ? t->ncols : sc->sl->width;
    uint8_t *use = arena_alloc(a, (size_t)width + 1);
    cold_columns_used(sc, use, width);
    use += sc->sl->src[src].base;
    if (t->ipk >= 0) use[t->ipk] = 0;
    for (int k = 0; k < 2; k++) {
        in->col[k] = k < c->k->n && (!k || c->f.flags & CF_TWO) && use[c->k->cols[k]] ? c->k->cols[k] : -1;
        if (in->col[k] < 0) continue;
        if (key_coll(t, c->k, k)) return false; /* (as they are compared, not as they are) */
        in->aff[k] = (int)t->cols[in->col[k]].aff;
        in->p[k] = arena_alloc_raw(a, sizeof *in->p[k] * ((size_t)c->total + 1));
        use[in->col[k]] = 0;
    }
    for (int i = 0; i < t->ncols; i++) {
        if (use[i]) return false;
    }
    int64_t *ids = arena_alloc_raw(a, sizeof *ids * ((size_t)c->total + 1));
    size_t m = 0;
    for (int i = 0; i < c->n; i++) {
        const size_t more = (size_t)(c->run[2 * i + 1] - c->run[2 * i]);
        if (!colidx_file_read(&c->f, c->run[2 * i], more, in->p[0] ? in->p[0] + m : NULL, in->p[1] ? in->p[1] + m : NULL, ids + m)) return false;
        m += more;
    }
    if ((in->p[0] && !cold_prefixes_readable(in->p[0], m, in->aff[0], c->f.flags & CF_INTS)) ||
        (in->p[1] && !cold_prefixes_readable(in->p[1], m, in->aff[1], c->f.flags & CF_INTS2))) return false;
    bool sorted = true;
    for (size_t i = 1; i < m && sorted; i++) sorted = ids[i] > ids[i - 1];
    if (!sorted) by_rowid(a, ids, in, m);
    *need = (Need){.ids = ids, .nids = (int)m, .looked = c->looked, .in = in};
    return true;
}

bool cold_by_index(Scan *sc, const Table *t, const Expr *where, Need *need) {
    Db *db = sc->ctx->db;
    Table *to = sc->sl->src[0].t;
    Arena *a = sc->ctx->arena;
    int nxp;
    const XPath *xp = xpaths_of(db, to, &nxp);
    Terms ts;
    ix_terms(a, where, to, nxp > 0, &ts);
    if (sc->order_by >= 0 && sc->order_by != ORDER_ITEM) ix_or_bounds(a, to, sc->order_by, &ts);
    not_null_terms(&ts, to, nxp > 0);
    Pick p[PICKS];
    const int n = ix_picks(to, xp, nxp, &ts, p);
    uint32_t tried = 0;
    ColdIndex best = {0};
    int have = -1;
    const uint64_t most = sc->look_most ? sc->look_most : cold_index_most(db, t);
    for (int round = 0; round < n; round++) {
        int at = -1;
        for (int i = 0; i < n; i++) {
            if (!(tried >> i & 1) && (at < 0 || p[i].est < p[at].est)) at = i;
        }
        tried |= 1u << at;
        const Pick *q = &p[at];
        if ((!q->ix.k && !q->ix.xp) || q->ix.automatic) continue; /* (rowids: cold_find_need) */
        if (have >= 0 && (best.total <= 16 || (q->in >= 0 && ts.t[q->at[q->in]].in->sub))) continue;
        KeyPair *pairs;
        int np;
        if (!ix_pairs(sc, to, &ts, q, &pairs, &np)) continue;
        ColdIndex c;
        uint64_t total;
        if (!cold_index_open(db, t, &q->ix, &c)) {
            if (c.missing && !need->make.k && !need->make.xp && have < 0) need->make = q->ix;
            continue;
        }
        c.exactly = sc->first_rows >= 0 && (sc->order_by >= 0 || sc->order_rowid);
        /* (one range may be of rows that lie close to each other: see below) */
        const bool fewer = cold_index_count(&c, a, pairs, np, have >= 0 ? best.total : np == 1 && most < t->root_rows / 4 ? t->root_rows / 4 : most, &total);
        if (total > 64 && (have < 0 || best.total / 2 > (uint64_t)sc->first_rows) && first_of_run(sc, &c, &ts, q, need)) return true;
        if (!fewer) continue;
        best = c;
        have = at;
    }
    if ((have < 0 || best.total / 16 > (uint64_t)sc->first_rows + 16) && passing_by_order(sc, t, where, &ts, p, n, need)) return true;
    if (have >= 0 && cold_from_entries(sc, 0, t, &best, need)) return true;
    if (have >= 0 && cold_index_ids(&best, a, need)) {
        if ((uint64_t)(need->nids - need->near) <= most) return true;
        *need = (Need){.make = need->make}; /* (not worth it) */
        return false;
    }
    if (have >= 0 && !need->make.k && !need->make.xp && cold_index_old(&best)) need->make = p[have].ix;
    return false;
}

/* ---- only how many ---- */

int64_t cold_counted(Scan *sc, const Expr *where) {
    Db *db = sc->ctx->db;
    Table *to = sc->sl->n == 1 ? sc->sl->src[0].t : NULL, *t = to ? to->origin : NULL;
    if (!t || sc->done || to->cold_work || to->matched || to->fts || t->part || db->dry || db->plan) return -1;
    if (!where) return (int64_t)t->root_rows;
    int nxp;
    const XPath *xp = xpaths_of(db, to, &nxp);
    Terms ts;
    ix_terms(sc->ctx->arena, where, to, nxp > 0, &ts);
    if (!ts.all) return -1;
    Pick p[PICKS];
    const int n = ix_picks(to, xp, nxp, &ts, p);
    for (int i = 0; i < n; i++) {
        const Pick *q = &p[i];
        if ((!q->ix.k && !q->ix.xp) || q->ix.automatic || q->in >= 0 || q->used != (1u << ts.n) - 1 || !pairs_tell(q)) continue;
        KeyPair *pairs;
        int np;
        ColdIndex c;
        if (!ix_pairs(sc, to, &ts, q, &pairs, &np) || np != 1 || !cold_index_open(db, t, &q->ix, &c) || c.made < t->root_gen) continue;
        bool exact = true;
        for (int j = 0; j < ts.n; j++) exact = exact && (!(q->on_items >> j & 1) || ts.t[j].exact);
        c.exactly = true;
        uint64_t total;
        if (exact && cold_index_count(&c, sc->ctx->arena, pairs, np, UINT64_MAX, &total) && c.exact) return (int64_t)total;
    }
    return -1;
}

/* ---- made anew ---- */

void cold_make_index(Db *db, Table *t, const Index *ix) {
    db->index_built = true;
    for (int plain = 0; plain < 2 && ix->k; plain++) {
        const size_t n = plain ? t->indexes.len : t->keys.len;
        const TableKey *k = plain ? t->indexes.items : t->keys.items;
        for (size_t i = 0; i < n; i++) {
            if (k[i].seq == ix->k->seq) colidx_make(t, &k[i]);
        }
    }
    if (!ix->xp) return;
    int n;
    const XPath *xp = xpaths_of(db, t, &n);
    for (int i = 0; i < n; i++) {
        if (xp[i].seq == ix->xp->seq && !xvals_table(db, t, &xp[i])) xvals_table(db, t, &xp[i]); /* (the second want makes it) */
    }
}
