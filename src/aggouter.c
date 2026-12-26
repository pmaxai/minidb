/* Aggregates of an enclosing query inside its subqueries: in SELECT cust,
 * (SELECT name || max(o.cust) FROM c) FROM o GROUP BY …, max() reads only
 * columns of o, so (as in SQLite) it is one of the outer query's
 * aggregates (WHERE and ON may have it only if the subquery groups, too). Binding tells it (Expr.agg_out, levels out); the
 * outer query binds its subqueries first, collects a copy of the call as
 * its own, and the subquery takes the finished value from it (eval.c). */
#include "select_int.h"

/* How many levels out the nearest column in e is (0: a column of its own
 * query, or a subquery; -1: no column). */
static int level(const Expr *e) {
    if (!e) return -1;
    if (e->sub || e->win) return 0;
    if (e->kind == EX_COLUMN) return e->depth - e->star_out; /* (what a folded subquery showed is the query's own) */
    int d = level(e->a);
    const int b = level(e->b), c = level(e->c);
    if (b >= 0 && (d < 0 || b < d)) d = b;
    if (c >= 0 && (d < 0 || c < d)) d = c;
    for (int i = 0; i < e->nargs; i++) {
        const int x = level(e->args[i]);
        if (x >= 0 && (d < 0 || x < d)) d = x;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        const int x = level(e->agg_order[i].e);
        if (x >= 0 && (d < 0 || x < d)) d = x;
    }
    return d;
}

bool agg_place(Expr *call, const BindScope *sc, DbError *err) {
    const int d = level(call), was = call->agg_out;
    call->agg_out = d > 0 ? d : 0;
    if (d <= 0) return true;
    if (sc->sel) sc->sel->no_memo = true;
    const EvalCtx *o = sc->outer;
    for (int i = 1; i < d; i++, o = o->parent) {
        if (o->sel) o->sel->no_memo = true;
    }
    if (o->sel && o->sel->agg_barred && was != d) { /* (else it bound before) */
        call->agg_out = 0;
        db_error(err, "misuse_of_aggregate", call->off, "misuse of aggregate: %s()", call->name);
        db_error_hint(err, "all columns in it are those of a query further out, so it is an aggregate of that one, whose WHERE and ON are tested before there are groups");
        return false;
    }
    if (o->sel) o->sel->outer_aggs = true;
    return true;
}

/* ---- walks over the subqueries of a query ---- */

typedef struct Walk {
    ExprList *calls; /* NULL: only whether there is a call with an argument */
    Arena *a;
    bool found;
} Walk;

static void walk_select(Walk *w, Select *q, int depth);

/* A copy of e as the query `by` levels out sees it. */
static Expr *pulled(Arena *a, const Expr *e, int by) {
    if (!e) return NULL;
    Expr *c = arena_alloc(a, sizeof *c);
    *c = *e;
    if (e->kind == EX_COLUMN) {
        c->depth -= by;
        c->star_depth = c->star ? c->depth : 0;
    }
    if (e->cache) c->cache = &c->cache_store;
    if (e->in) c->in = arena_alloc(a, sizeof *c->in);
    c->a = pulled(a, e->a, by);
    c->b = pulled(a, e->b, by);
    c->c = pulled(a, e->c, by);
    if (e->nargs) c->args = arena_alloc(a, sizeof(Expr *) * (size_t)e->nargs);
    for (int i = 0; i < e->nargs; i++) c->args[i] = pulled(a, e->args[i], by);
    if (e->nagg_order) c->agg_order = arena_alloc(a, sizeof(OrderTerm) * (size_t)e->nagg_order);
    for (int i = 0; i < e->nagg_order; i++) {
        c->agg_order[i] = e->agg_order[i];
        c->agg_order[i].e = pulled(a, e->agg_order[i].e, by);
    }
    return c;
}

/* depth: levels between e's query and the one that collects (0: its own
 * expressions, whose subqueries are looked into). */
static void walk_expr(Walk *w, Expr *e, int depth) {
    if (!e || (w->found && !w->calls)) return;
    if (e->sub) walk_select(w, e->sub, depth + 1);
    if (depth && e->kind == EX_FUNC && !e->win && aggregate_kind(e) != AGG_NONE) {
        if (!w->calls) {
            w->found = w->found || e->nargs > 0;
        } else if (e->agg_out == depth) {
            Expr *c = pulled(w->a, e, depth);
            c->agg_out = 0;
            vec_push(w->calls, c);
            e->agg = c->agg = (int)w->calls->len;
            return;
        }
    }
    walk_expr(w, e->a, depth);
    walk_expr(w, e->b, depth);
    walk_expr(w, e->c, depth);
    for (int i = 0; i < e->nargs; i++) walk_expr(w, e->args[i], depth);
    for (int i = 0; i < e->nagg_order; i++) walk_expr(w, e->agg_order[i].e, depth);
    for (int i = 0; e->win && i < e->win->npart; i++) walk_expr(w, e->win->part[i], depth);
    for (int i = 0; e->win && i < e->win->norder; i++) walk_expr(w, e->win->order[i].e, depth);
}

static void walk_select(Walk *w, Select *q, int depth) {
    for (; q; q = q->next) {
        if (q->compound) walk_select(w, q->compound, depth);
        for (int i = 0; i < q->nctes; i++) walk_select(w, q->ctes[i].sel, depth);
        for (int i = 0; i < q->nfrom; i++) { /* (a FROM subquery sees what its query sees around it) */
            if (q->from[i].sub) walk_select(w, q->from[i].sub, depth);
            walk_expr(w, q->from[i].on, depth);
        }
        for (int i = 0; i < q->ncols; i++) walk_expr(w, q->cols[i].e, depth);
        walk_expr(w, q->where, depth);
        for (int i = 0; i < q->ngroup; i++) walk_expr(w, q->group[i], depth);
        walk_expr(w, q->having, depth);
        for (int i = 0; i < q->norder; i++) walk_expr(w, q->order[i].e, depth);
    }
}

void agg_pull(Expr *e, ExprList *calls, Arena *a) {
    Walk w = {calls, a, false};
    walk_expr(&w, e, 0);
}

bool agg_in_subs(Select *s) {
    if (!s->subs && !s->having && !s->norder) return false; /* (these two bind later) */
    if (!s->sub_aggs) {
        Walk w = {NULL, NULL, false};
        for (int i = 0; i < s->ncols; i++) walk_expr(&w, s->cols[i].e, 0);
        walk_expr(&w, s->having, 0);
        for (int i = 0; i < s->norder; i++) walk_expr(&w, s->order[i].e, 0);
        s->sub_aggs = w.found ? 1 : -1;
        s->subs = s->subs || w.found;
    }
    return s->sub_aggs > 0;
}
