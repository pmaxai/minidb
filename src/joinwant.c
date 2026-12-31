/* What the query wants sorted, for the planner of loops (joincost.c): the
 * terms of ORDER BY, GROUP BY or DISTINCT, and how many rows of them a LIMIT
 * lets through. */
#include "aggregate.h"
#include "joincost_int.h"

static void want(Plan *p, const Expr *e, bool desc, bool ends, const Select *q) {
    Wanted *w = &p->want;
    if (e->kind == EX_LITERAL && e->lit.type == VT_INT && !e->bound && !e->truefalse && e->lit.u.i > 0 && e->lit.u.i <= q->ncols) {
        for (int i = 0; i < q->ncols; i++) {
            if (q->cols[i].e->kind == EX_STAR) { /* (its number is another then) */
                w->cut = true;
                return;
            }
        }
        e = q->cols[e->lit.u.i - 1].e;
    }
    if (e->konst) return;
    if (w->n == WANTED) {
        w->cut = true;
        return;
    }
    w->desc[w->n] = desc;
    w->ends[w->n] = ends;
    w->reads[w->n] = access_reads(p->sc->sl, e);
    w->e[w->n++] = e;
}

/* Does DISTINCT change nothing: no two rows of the one table alike in what
 * is selected? (SQLite: the rowid is there, or all columns of a unique index
 * but those that WHERE fixes, none of them possibly NULL.) */
static bool never_alike(const Plan *p, const Select *q) {
    if (p->n != 1) return false;
    const Table *t = p->sc->sl->src[0].t;
    bool star = false;
    for (int i = 0; i < q->ncols; i++) {
        star |= q->cols[i].e->kind == EX_STAR;
        const Expr *e = q->cols[i].e;
        while (e->kind == EX_COLLATE) e = e->a;
        if (jc_column(p->sc, 0, e) == t->ncols) return true;
    }
    if (star && t->ipk >= 0) return true;
    for (size_t x = 0; x < t->keys.len; x++) {
        const TableKey *k = &t->keys.items[x];
        int j = 0;
        for (; j < k->n; j++) {
            const int c = k->cols[j], coll = key_coll(t, k, j);
            bool there = star && coll == t->cols[c].coll;
            for (int i = 0; i < q->ncols && !there; i++) there = jc_column(p->sc, 0, q->cols[i].e) == c && expr_collation(q->cols[i].e) == coll;
            there = there && t->cols[c].not_null;
            for (int i = 0; i < 2 * p->nt && !there; i++) {
                const Handle *h = &p->t[i / 2].h[i % 2];
                there = h->how == H_EQ && !h->null && !h->is && !h->need && h->col == c && h->coll == coll;
            }
            if (!there) break;
        }
        if (j == k->n) return true;
    }
    return false;
}

/* All columns, for SELECT DISTINCT *. */
static void want_all(Plan *p, const Select *q) {
    for (int s = 0; s < p->n; s++) {
        const Source *src = &p->sc->sl->src[s];
        for (int c = 0; c < src->t->ncols; c++) {
            if (src->hidden && src->hidden[c]) continue;
            Expr *e = arena_alloc(p->sc->ctx->arena, sizeof *e);
            *e = (Expr){.kind = EX_COLUMN, .col = src->base + c, .aff = src->t->cols[c].aff, .coll = src->t->cols[c].coll};
            want(p, e, false, false, q);
        }
    }
}

/* SELECT DISTINCT with the same list as ORDER BY, in whatever directions
 * (NULLs at the usual end): groups for SQLite. */
static bool distinct_groups(const Select *q) {
    if (!q->distinct || q->norder != q->nres || !q->res || q->nwin) return false;
    for (int i = 0; i < q->norder; i++) {
        const OrderTerm *o = &q->order[i];
        if (o->nulls == (o->desc ? 1 : 2) || (o->e->kind == EX_COLLATE && q->res[i]->kind != EX_COLLATE) || !expr_same(order_term(q, i), q->res[i])) return false;
    }
    return true;
}

/* Is there one aggregate function in e, and *call the same one so far, and no
 * column outside of it? */
static bool one_call(const Expr *e, const Expr **call) {
    if (!e || e->konst) return true;
    if (e->win || e->sub || (e->kind == EX_COLUMN && !e->depth)) return false;
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) {
        if (*call && !expr_same(*call, e)) return false;
        *call = e;
        return true;
    }
    if (!one_call(e->a, call) || !one_call(e->b, call) || !one_call(e->c, call)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!one_call(e->args[i], call)) return false;
    }
    return true;
}

/* One row of totals: SQLite wants what a lone f(DISTINCT x) reads sorted by x. */
static void want_distinct(Plan *p, const Select *q) {
    const Expr *call = NULL;
    for (int i = 0; i < q->ncols; i++) {
        if (!one_call(q->cols[i].e, &call)) return;
    }
    if (!one_call(q->having, &call) || !call || !call->distinct || call->nargs != 1 + call->agg_filter || call->nagg_order) return;
    const AggKind k = aggregate_kind(call);
    if (k == AGG_MIN || k == AGG_MAX) return;
    Expr *x = call->args[0];
    if (x->kind == EX_CASE && x->agg_filter) x = x->args[1]; /* (CASE WHEN … THEN x END: FILTER) */
    ResultCol col = {.e = x};
    if (never_alike(p, &(Select){.cols = &col, .ncols = 1})) return;
    p->want.any = p->want.fewer = true;
    want(p, x, false, false, q);
}

void jc_find_wanted(Plan *p) {
    const Select *q = p->sc->ctx->sel;
    Wanted *w = &p->want;
    w->limit = -1;
    if (!q || q->from != p->sc->items) return;
    for (int i = 0; !q->ngroup && i < q->ncols; i++) {
        if (!agg_find(q->cols[i].e)) continue;
        want_distinct(p, q);
        return;
    }
    if (q->ngroup || distinct_groups(q)) {
        w->any = true;
        w->group = q->ngroup;
        w->by = q->ngroup ? (const Expr *const *)q->group : q->res;
        w->nby = q->ngroup ? q->ngroup : q->nres;
        for (int i = 0; i < w->nby; i++) {
            const int at = w->n;
            want(p, w->by[i], !w->group && q->order[i].desc, false, q);
            if (w->n > at) w->term[at] = i;
        }
        return;
    }
    w->fewer = q->distinct;
    w->lists = q->of_end;
    if (q->norder) {
        for (int i = 0; i < q->norder; i++) want(p, order_term(q, i), q->order[i].desc, q->order[i].nulls == (q->order[i].desc ? 1 : 2), q);
    } else if (q->distinct && !never_alike(p, q)) {
        w->any = true;
        for (int i = 0; i < q->ncols; i++) {
            if (q->cols[i].e->kind != EX_STAR) want(p, q->cols[i].e, false, false, q);
            else want_all(p, q);
        }
    }
    const Expr *l = q->limit;
    if (l && (l->kind != EX_LITERAL || (l->bound && !l->folded) || l->lit.type != VT_INT || l->lit.u.i < 0)) return; /* (not known before) */
    if (l && q->one_row && l->lit.u.i != 1) return; /* (LIMIT 3 becomes LIMIT 3 <> 0 there) */
    if (q->one_row) w->limit = 0;
    else if (l) w->limit = jc_l((uint64_t)l->lit.u.i);
}
