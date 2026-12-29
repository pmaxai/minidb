/* A WITH table that several places of a statement read is stored once for all
 * of them, whole. But each may want few of its rows:
 *
 *   WITH m AS (SELECT customer, day, count(*) AS n FROM orders GROUP BY customer, day)
 *   SELECT a.day, a.n, b.n FROM m a, m b WHERE a.customer = 5 AND b.customer = 7
 *
 * Such a place reads a query of its own, a copy, which is told what the place
 * wants of it before it runs (push.c), as if nothing else read the table. If
 * the copy has to group, sort or join rows, only where that is = or IN with
 * constants for its rows, and where it reads a large table: SQLite stores
 * these once, whose rows come in the order of the whole. One that passes on
 * the rows of a UNION ALL alone is read so whenever it is told anything
 * (SQLite, too, merges it into each place). Not with random() in it.
 *
 * On the syntax tree, before the WITH table ran; the copy is in the
 * statement arena. */
#include "cteown.h"

#include "astwalk.h"
#include "ast_copy.h"
#include "fold_int.h"
#include "functions.h"
#include "itemcols.h"

#include <string.h>

enum { DEEP = 12, SEEN = 2000, VALUES = 64 };

/* ---- what gives the same rows each time ---- */

static bool steady(Fold *f, const Select *q, size_t scope, int level);

static bool steady_expr(Fold *f, const Expr *e, size_t scope, int level) {
    if (!e) return true;
    if (e->kind == EX_FUNC) {
        const FuncDef *d = find_function(e->name);
        if (d && d->nondet) return false;
    }
    if (e->sub && !steady(f, e->sub, scope, level + 1)) return false;
    if (!steady_expr(f, e->a, scope, level) || !steady_expr(f, e->b, scope, level) || !steady_expr(f, e->c, scope, level)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!steady_expr(f, e->args[i], scope, level)) return false;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (!steady_expr(f, e->agg_order[i].e, scope, level)) return false;
    }
    const WindowSpec *w = e->win;
    for (int i = 0; w && i < w->npart; i++) {
        if (!steady_expr(f, w->part[i], scope, level)) return false;
    }
    for (int i = 0; w && i < w->norder; i++) {
        if (!steady_expr(f, w->order[i].e, scope, level)) return false;
    }
    return true;
}

static bool steady_core(Fold *f, const Select *q, size_t scope, int level) {
    if (q->values || q->nctes || q->nwin || q->nested) return false; /* (or a WINDOW clause: not looked into) */
    for (int i = 0; i < q->ncols; i++) {
        if (!steady_expr(f, q->cols[i].e, scope, level)) return false;
    }
    for (int k = 0; k < q->nfrom; k++) {
        const FromItem *it = &q->from[k];
        Named n;
        if (!steady_expr(f, it->on, scope, level) || !fold_named(f, it, scope, &n)) return false;
        if (n.q && !steady(f, n.q, n.scope, level + 1)) return false;
    }
    for (int i = 0; i < q->ngroup; i++) {
        if (!steady_expr(f, q->group[i], scope, level)) return false;
    }
    for (int i = 0; i < q->norder; i++) {
        if (!steady_expr(f, q->order[i].e, scope, level)) return false;
    }
    return steady_expr(f, q->where, scope, level) && steady_expr(f, q->having, scope, level) && steady_expr(f, q->limit, scope, level) &&
           steady_expr(f, q->offset, scope, level);
}

static bool steady(Fold *f, const Select *q, size_t scope, int level) {
    if (level > DEEP || ++f->nodes > SEEN) return false;
    if (!q->compound) return steady_core(f, q, scope, level);
    for (const Select *c = q->compound; c; c = c->next) {
        if (!steady_core(f, c, scope, level)) return false;
    }
    return !q->nctes && !q->limit && !q->offset;
}

/* ---- what passes rows on ---- */

static bool plain(Fold *f, const Select *q, size_t scope, int level);

static bool plain_core(Fold *f, const Select *q, size_t scope, int level) {
    if (q->distinct || q->ngroup || q->having || q->nfrom != 1 || q->norder || q->limit || q->offset) return false;
    for (int i = 0; i < q->ncols; i++) {
        const Expr *e = q->cols[i].e;
        if (agg_find(e) || has_window(e) || expr_has_subquery(e)) return false;
    }
    Named n;
    return fold_named(f, &q->from[0], scope, &n) && (n.t || plain(f, n.q, n.scope, level + 1));
}

/* Is q no more than the rows of one table, or those of a UNION ALL of such? */
static bool plain(Fold *f, const Select *q, size_t scope, int level) {
    if (level > DEEP || ++f->nodes > 2 * SEEN) return false;
    if (!q->compound) return plain_core(f, q, scope, level);
    if (q->norder || q->limit || q->offset) return false;
    for (const Select *c = q->compound; c; c = c->next) {
        if ((c->next && c->next_op != CO_UNION_ALL) || !plain_core(f, c, scope, level)) return false;
    }
    return true;
}

/* ---- what the copy was told ---- */

static bool constant(const Expr *e) { return !expr_has_kind(e, EX_COLUMN) && !expr_has_subquery(e); }

/* Is e a comparison that few rows pass? */
static bool few(const Expr *e) {
    if (e->kind == EX_BINARY && (e->op == OP_EQ || e->op == OP_IS)) return constant(e->a) != constant(e->b);
    if (e->kind != EX_IN || e->negated || e->sub || e->rown || e->nargs > VALUES || constant(e->a)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!constant(e->args[i])) return false;
    }
    return true;
}

/* Has w, which was `was`, got a term (sharp: one that few rows pass)? */
static bool told(const Expr *w, const Expr *was, bool sharp) {
    while (w && w != was) {
        const bool more = w->kind == EX_BINARY && w->op == OP_AND;
        if (!sharp || few(more ? w->b : w)) return true;
        w = more ? w->a : NULL;
    }
    return false;
}

/* The WITH tables in sight that q names are read once more. */
static void read_more(Db *db, const Select *q, size_t scope) {
    for (size_t i = 0; i < scope && i < db->ctes.len; i++) {
        Cte *c = db->ctes.items[i];
        if (c->reads && select_reads_table(q, c->name)) c->reads++;
    }
}

bool cte_own_query(EvalCtx *ctx, FromItem *it, const Cte *c) {
    Db *db = ctx->db;
    const Select *s = ctx->sel, *q = c->sel;
    if (it->own_tried || name_probe) return false;
    it->own_tried = true;
    if (!s || c->reads < 2 || c->stored || c->table || c->busy || c->working || db->changing || cte_is_recursive(c)) return false;
    if (q->ran || q->pushed || q->fold_tried || it->natural || it->nusing || !fold_same_names(db, q, c->scope)) return false;
    bool asks = s->where || s->limit;
    for (int k = 0; k < s->nfrom; k++) asks = asks || s->from[k].on;
    if (!asks) return false;
    Arena *a = ctx->arena;
    Fold f = {.db = db, .a = a};
    if (!steady(&f, q, c->scope, 0)) return false;
    const bool passes = plain(&f, q, c->scope, 0);
    if (!passes && !query_reads_large(db, a, q, c->scope)) return false;
    const Expr whole = {.kind = EX_SUBQUERY, .off = q->off, .end = q->off, .sub = (Select *)q};
    Select *own = ast_copy_expr(a, &whole, NULL, NULL)->sub;
    own->strict = !passes || q->compound;
    push_into(ctx, it, own, c->cols, c->cols ? c->ncols : 0, c->scope);
    /* every core has to gain by it */
    const Select *was = q->compound ? q->compound : q;
    bool worth = true;
    for (const Select *n = own->compound ? own->compound : own; n && worth; n = own->compound ? n->next : NULL, was = was->next) worth = told(n->where, was->where, !passes);
    if (!worth && !(passes && own->limit)) return false;
    const Named as = {.cols = c->cols, .ncols = c->cols ? c->ncols : 0};
    const FromItem *now = fold_read_as(&f, it, &as, own);
    it->sub = own;
    it->alias = now->alias;
    it->names = now->names;
    read_more(db, q, c->scope);
    return true;
}

bool cte_only_reader(EvalCtx *ctx, FromItem *it, const Cte *c) {
    Db *db = ctx->db;
    Select *q = c->sel;
    if (!ctx->sel || !ctx->parent || c->outer != ctx->parent || c->reads != 1 || c->stored || c->table || c->busy || c->working || name_probe) return false;
    if (db->plan || db->changing || cte_is_recursive(c) || q->ran || q->pushed || q->fold_tried || !fold_same_names(db, q, c->scope)) return false;
    Fold f = {.db = db, .a = ctx->arena};
    const Named as = {.cols = c->cols, .ncols = c->cols ? c->ncols : 0};
    const FromItem *now = fold_read_as(&f, it, &as, q);
    it->sub = q;
    it->alias = now->alias;
    it->names = now->names;
    return true;
}
