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
#include "store.h"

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

bool cold_index_open(Db *db, const Table *t, const Index *ix, ColdIndex *c) {
    memset(c, 0, sizeof *c);
    c->db = db;
    c->t = t;
    c->col = ix->k ? ix->k->cols[0] : -1;
    c->missing = true;
    const DirEntry *e = store_index(db, t, ix->k ? ix->k->seq : VALUES_SEQ | ix->xp->seq);
    if (!e) return false;
    c->missing = false;
    c->made = e->src_gen;
    if (!colidx_file_open(&c->f, db->pager, e->root, (uint64_t)e->last_rowid, ix->k ? c->col : COLIDX_VALUES)) return false;
    c->pairs = c->f.flags & CF_TWO && c->f.flags & CF_WHOLE;
    return true;
}

/* The entries [*from, *to) that p asks for (all with its first value, if
 * the file cannot tell more). */
static bool entries(const ColdIndex *c, const KeyPair *p, uint64_t *from, uint64_t *to) {
    if (!colidx_file_rank(&c->f, p->lo0, false, 0, from) || !colidx_file_rank(&c->f, p->hi0, true, *from, to)) return false;
    if (!c->pairs || p->lo0 != p->hi0 || *from == *to || (!p->lo1 && p->hi1 == UINT64_MAX)) return true;
    const uint64_t end = *to;
    return colidx_file_rank2(&c->f, *from, end, p->lo1, false, from) && colidx_file_rank2(&c->f, *from, end, p->hi1, true, to);
}

uint64_t cold_index_most(Db *db, const Table *t) { return t->root_rows / 8 / cold_descent(db, t) + 100; }

bool cold_index_count(ColdIndex *c, Arena *a, const KeyPair *p, int n, uint64_t most, uint64_t *total) {
    c->run = arena_alloc_raw(a, sizeof *c->run * 2 * ((size_t)n + 1));
    c->p = p;
    c->n = n;
    *total = 0;
    for (int i = 0; i < n; i++) {
        if (!entries(c, &p[i], &c->run[2 * i], &c->run[2 * i + 1])) return false;
        *total += c->run[2 * i + 1] - c->run[2 * i];
        if (*total > most) return false;
    }
    c->total = *total;
    return true;
}

/* Rows changed since the index was stored: those whose first column is in
 * one of the pairs (all, if there are none, or for values of expressions). */
typedef struct Later {
    int col;
    const KeyPair *p;
    int n;
    Arena a;
    VEC(int64_t) ids;
} Later;

static bool later_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Later *l = ud;
    if (l->p && l->col >= 0) {
        Dec d = {data, data + len, true};
        for (int c = 0; c < l->col && d.p < d.end; c++) dec_skip(&d);
        const Value v = d.p < d.end ? dec_value(&d, &l->a) : v_null();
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

static bool changed_since(const ColdIndex *c, bool all, uint64_t most, Later *l) {
    *l = (Later){.col = c->col, .p = all ? NULL : c->p, .n = c->n};
    arena_init(&l->a, 4096);
    const bool ok = store_changed_rows(c->db, c->t, c->made, (size_t)c->t->root_rows / 16 + 1000, later_row, l) && l->ids.len <= most;
    arena_free(&l->a);
    return ok;
}

bool cold_index_ids(const ColdIndex *c, Arena *a, Need *need) {
    Later l;
    bool ok = changed_since(c, false, cold_index_most(c->db, c->t), &l);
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
    }
    vec_free(&l.ids);
    return ok;
}

static bool in_ids(const int64_t *v, size_t n, int64_t x) {
    size_t lo = 0, hi = n;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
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

bool cold_index_first(const ColdIndex *c, Arena *a, uint64_t from, uint64_t to, bool second, uint64_t k, bool back, Need *need) {
    enum { BATCH = 64 };
    Db *db = c->db;
    const uint64_t most = cold_index_most(db, c->t);
    Later l;
    if (k > most || (second && !c->pairs)) return false;
    bool ok = changed_since(c, true, most, &l);
    VEC(int64_t) ids = {0};
    uint64_t pfx[BATCH], last = 0, got = 0;
    int64_t rid[BATCH];
    bool more = k > 0;
    for (uint64_t at = 0; ok && more && at < to - from;) {
        const size_t n = to - from - at < BATCH ? (size_t)(to - from - at) : BATCH;
        ok = colidx_file_read(&c->f, back ? to - at - n : from + at, n, second ? NULL : pfx, second ? pfx : NULL, rid);
        for (size_t j = 0; j < n && ok && more; j++) {
            const size_t i = back ? n - 1 - j : j;
            if (got >= k && pfx[i] != last) {
                more = false;
                break;
            }
            last = pfx[i];
            if (l.ids.len && in_ids(l.ids.items, l.ids.len, rid[i])) continue;
            bool there = false; /* (it may have been deleted) */
            ok = bt_get(db->pager, c->t->root, rid[i], seen_row, &there) && ids.len < most * 2;
            if (!there) continue;
            vec_push(&ids, rid[i]);
            got++;
        }
        at += n;
    }
    if (ok) {
        int64_t *all = arena_alloc_raw(a, sizeof *all * (ids.len + l.ids.len + 1));
        if (ids.len) memcpy(all, ids.items, sizeof *all * ids.len);
        if (l.ids.len) memcpy(all + ids.len, l.ids.items, sizeof *all * l.ids.len);
        need->nids = cold_unique_ids(all, ids.len + l.ids.len);
        need->ids = all;
    }
    vec_free(&ids);
    vec_free(&l.ids);
    return ok;
}

/* ---- which index, for a query of one table ---- */

/* ORDER BY … LIMIT behind the pick's equalities: only the first rows of
 * its run matter, if WHERE lets all of the run through (or none: all have
 * the same first value). */
static bool first_of_run(const Scan *sc, const ColdIndex *c, const Terms *ts, const Pick *p, Need *need) {
    if (sc->first_rows < 0 || sc->order_by < 0 || !ts->all || p->range || p->in >= 0 || p->n != 1 || c->n != 1 || p->ix.n < 2) return false;
    if (p->used != (1u << ts->n) - 1 || c->p[0].lo0 != c->p[0].hi0) return false;
    const Expr *item = p->ix.xp ? p->ix.xp->e[1] : NULL;
    if (item ? item->kind != EX_COLUMN || item->col != sc->order_by || p->ix.xp->coll[1] : p->ix.k->cols[1] != sc->order_by || key_coll(c->t, p->ix.k, 1)) return false;
    return cold_index_first(c, sc->ctx->arena, c->run[0], c->run[1], true, (uint64_t)sc->first_rows, sc->last_rows, need);
}

bool cold_by_index(Scan *sc, const Table *t, const Expr *where, Need *need) {
    Db *db = sc->ctx->db;
    Table *to = sc->sl->src[0].t;
    Arena *a = sc->ctx->arena;
    int nxp;
    const XPath *xp = xpaths_of(db, to, &nxp);
    Terms ts;
    ix_terms(a, where, to, nxp > 0, &ts);
    Pick p[PICKS];
    const int n = ix_picks(to, xp, nxp, &ts, p);
    uint32_t tried = 0;
    ColdIndex best = {0};
    int have = -1;
    const uint64_t most = cold_index_most(db, t);
    for (int round = 0; round < n; round++) {
        int at = -1;
        for (int i = 0; i < n; i++) {
            if (!(tried >> i & 1) && (at < 0 || p[i].est < p[at].est)) at = i;
        }
        tried |= 1u << at;
        const Pick *q = &p[at];
        if ((!q->ix.k && !q->ix.xp) || q->ix.automatic) continue; /* (rowids: cold_find_need) */
        if (have >= 0 && (best.total <= 16 || (q->in >= 0 && ts.t[q->at[q->in]].in->sub))) continue;
        const KeyPair *pairs;
        int np;
        if (!ix_pairs(sc, to, &ts, q, &pairs, &np)) continue;
        ColdIndex c;
        uint64_t total;
        if (!cold_index_open(db, t, &q->ix, &c)) {
            if (c.missing && !need->make.k && !need->make.xp && have < 0) need->make = q->ix;
            continue;
        }
        if (!cold_index_count(&c, a, pairs, np, have >= 0 ? best.total : most, &total)) {
            /* (too many rows, but the first of them may do) */
            if (have < 0 && np == 1 && entries(&c, &pairs[0], &c.run[0], &c.run[1]) && first_of_run(sc, &c, &ts, q, need)) return true;
            continue;
        }
        best = c;
        have = at;
    }
    if (have < 0) return false;
    if (best.total > 64 && first_of_run(sc, &best, &ts, &p[have], need)) return true;
    return cold_index_ids(&best, a, need);
}

/* ---- made anew ---- */

void cold_make_index(Db *db, Table *t, const Index *ix) {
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
