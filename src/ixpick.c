/* Which index finds the rows of a one-table scan (scan_pick), and which
 * gives them in the order asked for (scan_order_index).
 *
 * An index helps with the conditions on its first items (columns, or
 * expressions, each under its collation): equalities on leading ones (one
 * of them may be an IN list), then bounds on the next. A partial one only
 * where WHERE implies its own condition; it may then also be read whole.
 * Candidates are tried in the order of how many rows SQLite would expect
 * from each; the number of rows an index really has for its conditions is
 * known from two binary searches, so when the first finds many, others get
 * their chance. */
#include "ixpick_int.h"
#include "keysort.h"
#include "vecscan.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* EXPLAIN's line of the index used; notes from plan_at on are of
 * subqueries that gave values: they go after it. */
static void note(Scan *sc, const Table *t, const Index *ix, bool search, const char *how, size_t plan_at, bool again) {
    Db *db = sc->ctx->db;
    if (!db || !db->plan) return;
    const char **line = db->plan->items;
    if (again && sc->note_at < db->plan->len) { /* (another index instead: its line goes) */
        plan_at = sc->note_at;
        db->plan->len--;
        memmove(line + plan_at, line + plan_at + 1, sizeof *line * (db->plan->len - plan_at));
    }
    const size_t n = db->plan->len;
    char name[160];
    ix_name(t, ix, name, sizeof name);
    plan_note(db, "%s %s USING %s%s", search ? "SEARCH" : "SCAN", sc->sl->src[0].name, name, how);
    sc->note_at = SIZE_MAX;
    if (db->plan->len != n + 1) return; /* (it is there already: a subquery run again) */
    line = db->plan->items;
    const char *last = line[n];
    memmove(line + plan_at + 1, line + plan_at, sizeof *line * (n - plan_at));
    line[plan_at] = last;
    sc->note_at = plan_at;
}

/* The scan reads the positions pos[0..n) of index ix, whose first `fixed`
 * items have one value in all of them. */
static void read_index(Scan *sc, const Table *t, const Index *ix, const uint32_t *pos, size_t n, int fixed) {
    sc->narrowed = true;
    sc->ix = pos;
    sc->ix_n = n;
    sc->next = 0;
    sc->ix_key = NULL;
    sc->ix_nkey = 0;
    sc->ix_neq = fixed;
    sc->xp = ix->xp;
    sc->xp_desc = false;
    if (ix->k) sc->ix_key = colidx_key_of(t, ix->k, &sc->ix_nkey);
}

/* Do the rows p finds pass all of WHERE? */
static bool all_exact(const Terms *ts, const Pick *p) {
    uint32_t exact = p->holds;
    for (int i = 0; i < ts->n; i++) exact |= ts->t[i].exact ? 1u << i : 0;
    return ts->all && (p->used & exact) == (1u << ts->n) - 1;
}

/* … the positions pos, which ascend. */
static void read_rows(Scan *sc, Table *t, const uint32_t *pos, size_t n) {
    static const int rowids[1];
    read_index(sc, t, &(Index){0}, pos, n, 0);
    sc->ix_key = colidx_rowid_ordered(t) ? rowids : NULL; /* (no columns: by rowid, if the table is) */
}

static const Value *values_at(const void *ud, uint32_t at) { return ((const Table *)ud)->rows.items[at]->vals; }

/* The rows that an index with DESC items finds, the first `fixed` of which have
 * one value, in its order, as SQLite gives them (ours ascends): small tables.
 * NULL: it is not so. */
static uint32_t *by_desc(Scan *sc, Table *t, const XPath *xp, int fixed, const uint32_t *found, size_t n) {
    enum { SMALL = 4096, ITEMS = 16 };
    bool any = false, desc[ITEMS] = {false};
    int col[ITEMS];
    if (!xp || !xp->desc || xp->n > ITEMS || n < 2 || t->rows.len > SMALL) return NULL;
    for (int i = 0; i < xp->n; i++) {
        col[i] = xpath_col(xp, i);
        desc[i] = xp->desc[i];
        any |= desc[i] && i >= fixed;
    }
    const Table *v = any ? xvals_table(sc->ctx->db, t, xp) : NULL;
    if (!v) return NULL;
    KeyAt *a = arena_alloc_raw(sc->ctx->arena, sizeof *a * n);
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof *pos * n);
    memcpy(pos, found, sizeof *pos * n);
    u32_sort(pos, n);
    for (size_t i = 0; i < n; i++) a[i].at = pos[i];
    key_sort(&(KeySort){.vals = values_at, .ud = v, .col = col, .n = xp->n, .desc = desc}, a, n, false);
    for (size_t i = 0; i < n; i++) pos[i] = a[i].at;
    return pos;
}

bool scan_desc_walk(Scan *sc, int n, bool desc) {
    const XPath *xp = sc->xp;
    if (!xp || !xp->desc || !sc->ix || sc->reverse || sc->ix_neq + n > xp->n) return false;
    const bool its = xp->desc[sc->ix_neq];
    for (int i = 1; i < n; i++) {
        if (xp->desc[sc->ix_neq + i] != its) return false;
    }
    uint32_t *pos = by_desc(sc, sc->sl->src[0].t, xp, sc->ix_neq, sc->ix, sc->ix_n);
    if (!pos) return false;
    for (size_t i = 0, j = sc->ix_n; its != desc && i + 1 < j; i++) { /* (backwards) */
        const uint32_t was = pos[i];
        pos[i] = pos[--j];
        pos[j] = was;
    }
    sc->ix = pos;
    sc->xp = NULL;
    sc->ix_neq = 0;
    sc->xp_desc = true;
    return true;
}

/* The scan reads what p found; sorted: in p's order, which was asked for. */
static void take(Scan *sc, Table *t, const Terms *ts, const Pick *p, const Found *f, bool sorted, size_t plan_at) {
    const bool again = sc->picked;
    if (!sorted && f->pos && p->ix.automatic && p->in >= 0 && t->rows.len < LARGE_TABLE_ROWS) { /* (SQLite has no such index: the order of its scan) */
        uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof *pos * (f->n + 1));
        memcpy(pos, f->pos, sizeof *pos * f->n);
        u32_sort(pos, f->n);
        read_rows(sc, t, pos, f->n);
    } else if (f->pos) {
        const int fixed = p->in >= 0 ? p->in : p->n;
        const uint32_t *pos = sorted ? NULL : by_desc(sc, t, p->ix.xp, fixed, f->pos, f->n);
        read_index(sc, t, &p->ix, pos ? pos : f->pos, f->n, fixed);
        if (pos) sc->xp = NULL, sc->ix_neq = 0, sc->xp_desc = true; /* (no ORDER BY from it) */
    } else {
        read_index(sc, t, &(Index){0}, NULL, 0, 0);
        sc->next = f->from;
        sc->end = f->from + f->n;
    }
    sc->picked = true;
    sc->by_own = p->ix.automatic;
    sc->exact = all_exact(ts, p);
    const Db *db = sc->ctx->db;
    if (db && db->plan) note(sc, t, &p->ix, !p->whole, ix_conditions(t, ts, p, sc->ctx->arena), plan_at, again);
}

/* A correlated subquery runs once per outer row: an automatic index (sorted
 * the second time it is wanted) beats a scan each. So it is for the rows that
 * belong to one found otherwise, whose values are never written out. */
static bool automatic(Table *t, const Terms *ts, Pick *p) {
    if (t->auto_index || t->rows.len < ROWS_FROM(256)) return false;
    for (int i = 0; i < ts->n; i++) {
        const Term *x = &ts->t[i];
        if (!x->e || x->how != T_EQ || x->col < 0 || x->coll || (x->eq->konst && !x->eq->asked) || x->converts) continue;
        colidx_auto_add(t, x->col);
        const TableKey *k = colidx_key_for(t, x->col);
        if (!k) return false;
        *p = ix_pick(t, ts, (Index){.k = k, .n = k->n});
        return p->n > 0;
    }
    return false;
}

/* The column of the first ORDER BY term (only a hint), -1 if it is none. */
static int order_col(const Scan *sc, const Table *t) {
    const Select *q = sc->ctx->sel;
    if (!q || q->from != sc->items || !q->norder) return -1;
    const Expr *e = order_term(q, 0);
    return e->kind == EX_COLUMN && e->name ? table_find_column(t, e->name) : -1;
}

/* It is what p's index is sorted by after the items with one value. */
static bool in_order(const Scan *sc, const Table *t, const Pick *p) {
    const int col = order_col(sc, t);
    if (col < 0 || (!p->ix.k && !p->ix.xp) || p->n >= p->ix.n) return false;
    const Expr *item = p->ix.xp ? p->ix.xp->e[p->n] : NULL;
    return item ? item->kind == EX_COLUMN && item->col == col : p->ix.k->cols[p->n] == col;
}

/* a is tried before b, of which as many rows are expected: the order asked
 * for, then the rowids. */
static bool before(const Scan *sc, const Table *t, const Pick *a, const Pick *b) {
    return !in_order(sc, t, b) && (in_order(sc, t, a) || (!a->ix.k && !a->ix.xp));
}

static bool asks_subquery(const Terms *ts, const Pick *p) {
    return p->in >= 0 && ts->t[p->at[p->in]].in->sub;
}

/* Is one of p's bounds from an OR? */
static bool ts_or(const Terms *ts, const Pick *p) {
    for (int i = 0; i < ts->n; i++) {
        if ((p->on_items >> i & 1) && (ts->t[i].norlo || ts->t[i].norhi)) return true;
    }
    return false;
}

/* About how many rows of t a long list of whole numbers finds, w: col IN
 * (SELECT …), by some of its values; 0: not known. */
static size_t rows_about(const Scan *sc, Table *t, const Expr *w, int col) {
    enum { LONG = 512, TRIED = 16 };
    const Value *v;
    const size_t n = narrow_set(sc->ctx, w, &v);
    size_t found = 0;
    if (n < LONG) return 0;
    for (size_t i = 0; i < TRIED; i++) {
        const Value one = v[i * n / TRIED];
        const uint32_t *pos;
        size_t m = 0, from, to;
        if (one.type != VT_INT) return 0;
        if (col == ROWID ? !colidx_rowid_span(t, &one, false, &one, false, &from, &to) : !colidx_equal(t, col, one, sc->ctx->arena, &pos, &m)) return 0;
        found += col == ROWID ? to - from : m;
    }
    return n * found / TRIED;
}

/* The nearest rows are looked for among those of a list: is it so long that
 * the vectors' own lists find them sooner (scan_vec_wide)? Known without
 * looking all its values up. */
static bool too_long(Scan *sc, Table *t, const Expr *where, const Terms *ts, const Pick *p) {
    const Term *x = &ts->t[p->at[p->in]];
    if (!sc->topk_e || p->in != 0 || p->n != 1 || p->ix.xp) return false;
    const size_t m = rows_about(sc, t, x->in, p->ix.k ? x->col : ROWID);
    return m && scan_vec_wide(sc, where, NULL, 0, m, true);
}

bool scan_pick(Scan *sc, Table *t, const Expr *where) {
    if (!where) return false;
    Db *db = sc->ctx->db;
    int nxp;
    const XPath *xp = xpaths_of(db, t, &nxp);
    Terms ts;
    ix_terms(sc->ctx->arena, where, t, nxp > 0, &ts);
    const int by = order_col(sc, t);
    if (by >= 0) ix_or_bounds(sc->ctx->arena, t, by, &ts);
    const size_t plan_at = db && db->plan ? db->plan->len : 0;
    Pick p[PICKS];
    int n = ix_picks(t, xp, nxp, &ts, p);
    bool eq = false;
    for (int i = 0; i < n; i++) eq = eq || (p[i].n > 0 && p[i].in != 0);
    if (!eq && automatic(t, &ts, &p[n])) n++;
    int best = -1;
    Found f = {0};
    uint32_t tried = 0;
    for (int round = 0; round < n; round++) {
        int at = -1;
        for (int i = 0; i < n; i++) {
            if (tried >> i & 1) continue;
            if (at < 0 || p[i].est < p[at].est || (p[i].est == p[at].est && before(sc, t, &p[i], &p[at]))) at = i;
        }
        tried |= 1u << at;
        bool less = false; /* an index with these conditions and more was tried */
        for (int i = 0; i < n && !less; i++) less = i != at && (tried >> i & 1) && !(p[at].used & ~p[i].used);
        if (less && (best >= 0 || !p[at].ix.k || !colidx_built(t, p[at].ix.k))) continue;
        Found g;
        const bool wide = (p[at].range || p[at].whole) && !p[at].n;
        if (best >= 0 && (t->origin || f.n <= (wide ? 64 : 16))) break; /* (a stand-in's few rows say nothing about the table: cold.h) */
        if (best >= 0 && f.n <= 4096 && asks_subquery(&ts, &p[at])) continue; /* (which may cost more than all these rows) */
        if (sc->in_order && p[at].ix.k) colidx_make(t, p[at].ix.k);
        if (best < 0 && asks_subquery(&ts, &p[at])) {
            const Value *v;
            if (near_indexed(sc->ctx, &sc->sl->src[0], where) && scan_vec_first(sc, where, narrow_set(sc->ctx, ts.t[p[at].at[p[at].in]].in, &v))) return true;
            if (too_long(sc, t, where, &ts, &p[at])) return false;
        }
        if (!ix_find(sc, t, &ts, &p[at], &g)) continue;
        if (p[at].whole && g.n > t->rows.len / 8 && t->rows.len >= LARGE_TABLE_ROWS) continue; /* (rows all over memory: a scan is as fast) */
        const bool ids = best >= 0 && !p[best].ix.k && !p[best].ix.xp; /* (rows one after the other) */
        if (best >= 0 && g.n >= (wide && !p[best].range && !p[best].whole ? f.n / 8 : wide && ids ? f.n / 4 : f.n)) continue;
        best = at;
        f = g;
    }
    const char *how;
    const bool page = best >= 0 && p[best].range && ts_or(&ts, &p[best]) && in_order(sc, t, &p[best]);
    if (best < 0 || (f.n > 64 && !page)) { /* (an OR whose sides all have an index) */
        const size_t most = best < 0 ? t->rows.len / 4 : f.n / 4;
        Found g;
        bool tested;
        if (ix_find_or(sc, t, &ts, most, &g, &how, &tested)) {
            read_rows(sc, t, g.pos, g.n);
            sc->exact = tested;
            sc->picked = sc->ix_key != NULL;
            plan_note(db, "SEARCH %s USING %s", sc->sl->src[0].name, how);
            sc->note_at = db && db->plan ? db->plan->len - 1 : 0;
            return true;
        }
    }
    if (best < 0 || scan_vec_wide(sc, where, f.pos, f.from, f.n, p[best].in >= 0)) return false;
    take(sc, t, &ts, &p[best], &f, false, plan_at);
    return true;
}

/* ---- rows in the order asked for ---- */

typedef struct Order {
    const Expr *e;
    int col, coll;
} Order;

/* Do rows of ix come sorted by o[0..n) where its first `fixed` items have
 * one value? */
static bool sorts(const Table *t, const Index *ix, int fixed, const Order *o, int n) {
    int m = 0, j = fixed;
    while (m < n && j < ix->n && ix_is_item(t, o[m].e, o[m].col, o[m].coll, ix, j)) m++, j++;
    return m == n || (j == ix->n && o[m].col == ROWID); /* (then by rowid, which is unique) */
}

bool scan_order_index(Scan *sc, const Expr *where, const Expr *const *by, int nby, bool now) {
    Table *t = sc->sl->src[0].t;
    if (sc->sl->n != 1 || (sc->narrowed && !sc->picked) || t->rows.len == 0 || t->gen || t->stream || sc->reverse) return false;
    const char *named = sc->sl->src[0].indexed_by;
    if (named && !*named) return false; /* (NOT INDEXED) */
    int nxp, n = 0;
    const XPath *xp = xpaths_of(sc->ctx->db, t, &nxp);
    Terms ts;
    ix_terms(sc->ctx->arena, where, t, nxp > 0, &ts);
    if (nby > 0 && by[0]->kind == EX_COLUMN && !by[0]->depth && by[0]->col >= 0) ix_or_bounds(sc->ctx->arena, t, by[0]->col, &ts);
    Order *o = arena_alloc(sc->ctx->arena, sizeof *o * (size_t)(nby + 1));
    for (int i = 0; i < nby; i++) {
        Term x;
        if (!ix_own_side(by[i], t, nxp > 0, &x)) return false;
        const int coll = expr_collation(by[i]);
        bool one = false; /* (WHERE gives it one value) */
        for (int j = 0; j < ts.n && !one; j++) {
            const Term *w = &ts.t[j];
            one = w->e && w->how == T_EQ && !w->converts && w->coll == coll && w->col == x.col && (x.col != EXPRESSION || xpath_same(w->e, x.e, 0));
        }
        if (!one) o[n++] = (Order){x.e, x.col, x.col == ROWID ? 0 : coll};
    }
    sc->one_value = !n;
    if (!n) return true;
    if (sc->xp && sorts(t, &(Index){.xp = sc->xp, .n = sc->xp->n}, sc->ix_neq, o, n)) return true;
    Pick best = {0};
    bool have = false;
    Index ix;
    for (size_t i = 0; ix_at(t, xp, nxp, i, &ix); i++) {
        if (!sc->narrowed && ix.automatic) continue; /* (automatic ones are for lookups) */
        const Pick p = ix_pick(t, &ts, ix);
        if (ix.xp && ix.xp->where && !p.used && !p.whole) continue;
        if (!p.used && (sc->narrowed || sc->only_used)) continue;
        if (!sorts(t, &ix, p.in >= 0 ? p.in : p.n, o, n)) continue;
        if (!have || p.est < best.est) best = p, have = true;
    }
    if (!have) return false;
    if (now && best.ix.k) colidx_make(t, best.ix.k);
    if (now && best.ix.xp && !xvals_table(sc->ctx->db, t, best.ix.xp)) xvals_table(sc->ctx->db, t, best.ix.xp); /* (as colidx_make) */
    Found f;
    if (!ix_find(sc, t, &ts, &best, &f)) return false;
    const size_t rows = !sc->narrowed ? t->rows.len : sc->ix ? sc->ix_n : sc->end - sc->next;
    if (f.n / 2 > rows + 8) return false;
    if (sc->only_used && f.n > t->rows.len / 8 && !all_exact(&ts, &best)) return false;
    const Db *db = sc->ctx->db;
    const size_t plan_at = db && db->plan ? db->plan->len : 0;
    if (best.used) {
        take(sc, t, &ts, &best, &f, true, plan_at);
    } else {
        read_index(sc, t, &best.ix, f.pos, f.n, 0);
        note(sc, t, &best.ix, false, " (in ORDER BY order)", plan_at, false);
    }
    return true;
}
