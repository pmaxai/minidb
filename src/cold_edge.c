/* Where the entries of some values begin and end in an index stored in the
 * file (cold_index.c). The prefixes stored there leave many texts alike
 * (https://…, 2026-12-…); but the entries lie in the order of the whole
 * values, so a binary search that reads the rows of a few of them finds the
 * place. A row changed since the index was stored says nothing about its
 * entry: such entries are passed over. */
#include "cold_int.h"

#include <string.h>

#include "btree.h"
#include "catrec.h"
#include "codec.h"

/* A few rows more are read rather than searched for. */
enum { FEW = 32, PASSED = 256 };

void cold_look_begin(ColdLook *l, ColdIndex *c) {
    const Table *t = c->t;
    *l = (ColdLook){.c = c};
    eval_ctx_for(&l->ctx, c->db, NULL, &l->err);
    arena_init(&l->a, 4096);
    eval_borrow(&l->ctx, &l->a);
    l->vals = xcalloc((size_t)t->ncols + 1, sizeof(Value));
    l->reads = xcalloc((size_t)t->ncols + 1, 1);
    const int n = c->xp ? c->xp->nreads : c->k->n < 2 ? c->k->n : 2;
    for (int i = 0; i < n; i++) {
        const int col = c->xp ? c->xp->reads[i] : c->k->cols[i];
        if (col < 0 || col >= t->ncols) continue; /* (the rowid) */
        l->reads[col] = true;
        if (col >= l->upto) l->upto = col + 1;
    }
}

void cold_look_end(ColdLook *l) {
    l->c->looked += l->looked;
    free(l->vals);
    free(l->reads);
    arena_free(&l->a);
}

/* Item i of the row in l->vals. */
static bool item(ColdLook *l, int i, Value *v) {
    const ColdIndex *c = l->c;
    if (c->k) {
        *v = l->vals[c->k->cols[i]];
        return true;
    }
    if (!eval_expr(&l->ctx, c->xp->e[i], v)) return false;
    *v = value_coll_key(&l->a, *v, c->xp->coll[i]);
    return true;
}

/* The columns that the index reads go to l->vals. */
static bool read_row(ColdLook *l, int64_t rowid, const uint8_t *data, uint32_t len) {
    const Table *t = l->c->t;
    Dec d = {data, data + len, true};
    for (int c = 0; c < l->upto; c++) {
        if (l->reads[c]) l->vals[c] = stored_value(&d, &l->a, &t->cols[c]);
        else if (d.p < d.end) dec_skip(&d);
        else l->vals[c] = v_null();
    }
    if (!d.ok) return false;
    if (t->ipk >= 0) l->vals[t->ipk] = v_int(rowid);
    l->ctx.row = l->vals;
    l->ctx.rowid = rowid;
    return true;
}

bool cold_look_item(ColdLook *l, int i, int64_t rowid, const uint8_t *data, uint32_t len, Value *v) {
    arena_reset(&l->a);
    return read_row(l, rowid, data, len) && item(l, i, v);
}

static bool compare(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    ColdLook *l = ud;
    if (!read_row(l, rowid, data, len)) return false;
    l->found = true;
    l->cmp = 0;
    for (int i = l->from; i < l->n && !l->cmp; i++) {
        Value v;
        if (!item(l, i, &v)) return false;
        if (l->keep) *l->keep = value_copy(l->keep_in, v);
        else l->cmp = value_compare(v, *l->v[i]);
    }
    return true;
}

bool cold_look(ColdLook *l, int64_t rowid) {
    l->found = false;
    l->looked++;
    arena_reset(&l->a);
    return bt_get_old(l->c->db->pager, l->c->t->root, rowid, l->c->made, compare, l);
}

/* How entry *i (or the first one after it that tells, *i then) compares;
 * end: none before that one does. */
static bool look_entry(ColdLook *l, uint64_t *i, uint64_t end) {
    int64_t ids[8];
    size_t have = 0, at = 0;
    for (uint64_t e = *i; e < end; e++) {
        if (at == have) {
            have = e == *i ? 1 : end - e < 8 ? (size_t)(end - e) : 8;
            at = 0;
            if (e - *i > PASSED || !colidx_file_read(&l->c->f, e, have, NULL, NULL, ids)) return false;
        }
        if (!cold_look(l, ids[at++])) return false;
        if (l->found) {
            *i = e;
            return true;
        }
    }
    *i = end;
    return true;
}

/* The first entry of [*lo, hi) that is not before the values l->v (after:
 * that is past them). */
static bool bound(ColdLook *l, uint64_t *lo, uint64_t hi, bool after) {
    const uint64_t end = hi;
    while (*lo < hi) {
        uint64_t mid = *lo + (hi - *lo) / 2;
        const uint64_t m = mid;
        if (!look_entry(l, &mid, end)) return false;
        if (mid < end && (l->cmp < 0 || (after && !l->cmp))) *lo = mid + 1;
        else hi = m;
    }
    return true;
}

/* The entries of [*from, *to), whose items before i are all equal, with v
 * in item i: equal prefixes there, so its rows are read. */
static bool narrow(ColdLook *l, int i, const Value *v, bool low, bool after, uint64_t *from, uint64_t *to) {
    l->from = i;
    l->n = i + 1;
    l->v[i] = v;
    uint64_t at = *from;
    if (!bound(l, &at, *to, after)) return false;
    *(low ? from : to) = at;
    return true;
}

/* The first entry at or after *i that tells something. */
static bool pass_changed(ColdLook *l, uint64_t *i, uint64_t end) {
    l->from = l->n = 0;
    return look_entry(l, i, end);
}

static bool rank(const ColdIndex *c, int i, uint64_t from, uint64_t to, uint64_t pfx, bool upto, uint64_t *at) {
    if (i && !(c->f.flags & CF_TWO)) { /* (an older file: all may have it) */
        *at = upto ? to : from;
        return true;
    }
    if (i) return colidx_file_rank2(&c->f, from, to, pfx, upto, at);
    if (!colidx_file_rank(&c->f, pfx, upto, 0, at)) return false;
    if (*at < from) *at = from;
    if (*at > to) *at = to;
    return true;
}

/* The bounds of p on item i among [*from, *to), which has them by their
 * prefixes: those that share a bound's prefix are looked at. */
static bool exact_ends(ColdLook *l, const KeyPair *p, int i, uint64_t few, uint64_t *from, uint64_t *to, bool *exact) {
    const uint64_t lo = i ? p->lo1 : p->lo0, hi = i ? p->hi1 : p->hi0;
    uint64_t end = *to, start = *from;
    if (!p->lo[i]) {
        *exact = *exact && lo <= 1;
    } else if (rank(l->c, i, *from, *to, lo, true, &end)) {
        if (end - *from <= few) *exact = *exact && end == *from;
        else if (!narrow(l, i, p->lo[i], true, p->lo_strict, from, &end)) return false;
    } else {
        return false;
    }
    if (!p->hi[i]) {
        *exact = *exact && hi == UINT64_MAX;
    } else if (rank(l->c, i, *from, *to, hi, false, &start)) {
        if (*to - start <= few) *exact = *exact && *to == start;
        else if (!narrow(l, i, p->hi[i], false, !p->hi_strict, &start, to)) return false;
    } else {
        return false;
    }
    return true;
}

bool cold_entries(ColdLook *l, const KeyPair *p, uint64_t *from, uint64_t *to) {
    ColdIndex *c = l->c;
    const uint64_t few = c->exactly ? 0 : FEW;
    c->exact = false;
    c->one = false;
    if (!colidx_file_rank(&c->f, p->lo0, false, p->lo0 > l->last ? l->behind : 0, from) || !colidx_file_rank(&c->f, p->hi0, true, *from, to)) return false;
    l->last = p->hi0;
    l->behind = *to;
    uint64_t f = *from, e = *to;
    if (f == e) return c->exact = c->one = true;
    bool exact = true;
    if (p->lo0 != p->hi0 || p->lo[0] != p->hi[0]) {
        if (!exact_ends(l, p, 0, few, &f, &e, &exact) || p->lo1 || p->hi1 != UINT64_MAX) exact = false;
        *from = f;
        *to = e < f ? f : e;
        c->exact = exact;
        return true;
    }
    if (!c->pairs || (c->exactly && p->lo[0] && !colidx_value_whole(*p->lo[0]))) { /* (one prefix may be many values) */
        if (!p->lo[0] || e - f <= few) return true;
        if (!exact_ends(l, &(KeyPair){p->lo0, p->hi0, 0, UINT64_MAX, {p->lo[0]}, {p->hi[0]}, false, false}, 0, 0, &f, &e, &exact) || !pass_changed(l, &f, e)) return true;
        *from = f;
        *to = e < f ? f : e;
        if (*from == *to) return c->exact = c->one = true;
    }
    c->one = true;
    if (!p->lo1 && p->hi1 == UINT64_MAX) return c->exact = true;
    if (!rank(c, 1, f, e, p->lo1, false, from) || !rank(c, 1, f, e, p->hi1, true, to)) return false;
    f = *from, e = *to;
    if (!exact_ends(l, p, 1, few, &f, &e, &exact)) return true;
    *from = f;
    *to = e < f ? f : e;
    c->exact = exact;
    return true;
}
