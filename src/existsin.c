/* WHERE EXISTS (SELECT … FROM acl a WHERE a.doc = c.doc AND a.usr = 42) as
 * c.doc IN (SELECT a.doc FROM acl a WHERE a.usr = 42): where EXISTS is one
 * of WHERE's AND terms the two keep the same rows, and by the second the
 * values are found once and lead to the rows of c: its index, a search among
 * those rows only, a join from the other side.
 *
 * Only where it is sure to pay: c is large (of a small table the order of
 * the rows would show which of the two it is), no other condition finds few
 * rows of it by an index, and the values are few: a condition of the subquery finds
 * them by an index, or its table is smaller than c. Else the subquery runs
 * per row until it is known what is better (subquery.c exists_by_set). */
#include "colindex.h"
#include "exec_int.h"
#include "select_int.h"
#include "vecscan.h"

#include <math.h>

enum { MOST_TABLES = 8 };

/* The stored tables of a FROM list: columns count through all of them, each
 * with one more for its rowid. */
typedef struct Tables {
    const Table *t[MOST_TABLES];
    int n;
} Tables;

/* The number of the table whose column e is, or -1; *c: its number there. */
static int table_of(const Tables *ts, const Expr *e, int *base, int *c) {
    *base = 0;
    if (e->kind != EX_COLUMN || e->depth) return -1;
    for (int i = 0; i < ts->n; *base += ts->t[i++]->ncols + 1) {
        if (e->col > *base + ts->t[i]->ncols) continue;
        *c = e->col < 0 ? ts->t[i]->ncols : e->col - *base;
        return i;
    }
    return -1;
}

/* About how many rows of table `of` (-1: any) an index finds by one of w's AND
 * terms, equal to a constant (any: also between bounds): the fewest;
 * INFINITY: none does. */
static double found_by(EvalCtx *ctx, const Tables *ts, const Expr *w, int of, bool any) {
    if (!w) return INFINITY;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const double a = found_by(ctx, ts, w->a, of, any), b = found_by(ctx, ts, w->b, of, any);
        return a < b ? a : b;
    }
    const bool list = w->kind == EX_IN || (any && w->kind == EX_BETWEEN);
    if (w->negated || w->rown || w->coll || w->sub || (!list && !(w->kind == EX_BINARY && (w->op == OP_EQ || (any && w->op >= OP_LT && w->op <= OP_GE))))) return INFINITY;
    for (int i = 0; i < w->nargs; i++) {
        if (!w->args[i]->konst) return INFINITY;
    }
    if (w->kind == EX_BETWEEN && !(w->b->konst && w->c->konst)) return INFINITY;
    for (int side = 0; side < (list ? 1 : 2); side++) {
        int base, c;
        const int i = table_of(ts, side ? w->b : w->a, &base, &c);
        if (i < 0 || (of >= 0 && i != of) || (!list && !(side ? w->a : w->b)->konst)) continue;
        const Table *t = ts->t[i];
        if (c != t->ncols && c != t->ipk && !colidx_of(t, c)) continue;
        const Scan sc = {.ctx = ctx};
        const Source src = {.t = (Table *)t, .base = base};
        return own_passing(&sc, t, access_rebased(ctx->arena, w, &src)) * (double)t->rows.len;
    }
    return INFINITY;
}

static bool pays(EvalCtx *ctx, const Select *s, const SourceList *sl, const Select *sub, const SubKey *k) {
    enum { FEW = 512, SOME = 1024 };
    const Table *changing = ((const Db *)ctx->db)->changing;
    Tables in = {.n = sub->nfrom}, out = {.n = sl->n};
    if (in.n > MOST_TABLES || out.n > MOST_TABLES) return false;
    for (int i = 0; i < in.n; i++) {
        const JoinKind how = sub->from[i].join;
        in.t[i] = sub_table(ctx, sub, i);
        if (!in.t[i] || table_cold(in.t[i]) || in.t[i] == changing || how == JOIN_LEFT || how == JOIN_RIGHT || how == JOIN_FULL) return false;
    }
    for (int i = 0; i < out.n; i++) out.t[i] = sl->src[i].t;
    int base, c;
    Expr o = *k->out;
    o.depth = 0;
    const int at = table_of(&out, &o, &base, &c);
    const Table *t = at < 0 ? NULL : out.t[at];
    if (!t || t->rows.len < LARGE_TABLE_ROWS || t->auto_index || t->fts || t->stream || t->gen || table_cold(t)) return false;
    if (found_by(ctx, &out, s->where, at, true) <= FEW) return false;
    /* (of a join another table may let few rows through) */
    const double rows = (double)t->rows.len, most = out.n == 1 ? rows / 2 : rows / 64 > SOME ? rows / 64 : SOME;
    if ((in.n == 1 && (double)in.t[0]->rows.len <= most) || found_by(ctx, &in, k->rest, -1, false) <= most) return true;
    if (in.n == 1 && out.n == 1 && near_capped(ctx, &(Source){.t = (Table *)in.t[0]}, k->rest)) return true; /* (the vectors' copies test all rows in the time of some hundred lookups) */
    if (in.n > 1 || (double)in.t[0]->rows.len > rows / 2 || found_by(ctx, &out, s->where, -1, true) <= FEW) return false;
    const Scan sc = {.ctx = ctx}; /* (a scan of the subquery's table that finds few) */
    const Source src = {.t = (Table *)in.t[0], .base = 0};
    return own_passing(&sc, in.t[0], access_rebased(ctx->arena, k->rest, &src)) * (double)in.t[0]->rows.len <= most;
}

/* Is no condition an error for some rows? (The distance to a vector of the
 * right length is none.) */
static bool never_fails(EvalCtx *ctx, const Select *sub, const Expr *rest) {
    if (!early_may_fail(rest, NULL)) return true;
    Table *t = sub->nfrom == 1 ? sub_table(ctx, sub, 0) : NULL;
    return t && !early_may_fail(rest, t) && near_capped(ctx, &(Source){.t = t}, rest);
}

/* e as IN, in place. */
static bool turn(EvalCtx *ctx, const Select *s, const SourceList *sl, Expr *e) {
    Select *sub = e->sub;
    SubKey k;
    if (!sub->correlated || sub->no_memo || sub->nouter != 1 || !sub_key(ctx, sub, &k) || k.coll || expr_collation(k.in) || expr_collation(k.out) || !k.rest) return false;
    if (!early_plain(k.rest) || !never_fails(ctx, sub, k.rest) || !pays(ctx, s, sl, sub, &k)) return false;
    for (int i = 0; i < sub->ncols; i++) {
        if (!sub->cols[i].e || has_aggregate(sub->cols[i].e)) return false; /* (one row whatever WHERE says) */
    }
    Arena *a = ctx->arena;
    Select *d = sub_without_key(ctx, sub, &k);
    d->cols = arena_alloc(a, sizeof *d->cols);
    d->cols[0] = (ResultCol){(Expr *)k.in, NULL, "k"};
    d->ncols = 1;
    d->outer = NULL;
    d->nouter = 0;
    d->ready = NULL;
    d->memo = NULL;
    d->plan = NULL;
    Expr *x = arena_alloc(a, sizeof *x);
    *x = *k.out;
    x->depth = x->star_depth = x->star_out = 0;
    *e = (Expr){.kind = EX_IN, .off = e->off, .end = e->end, .height = e->height, .a = x, .sub = d};
    e->in = arena_alloc(a, sizeof *e->in);
    return true;
}

static bool has_exists(const Expr *w) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return has_exists(w->a) || has_exists(w->b);
    return w->kind == EX_EXISTS && !w->negated;
}

static bool each(EvalCtx *ctx, const Select *s, const SourceList *sl, Expr *w, const BindScope *scope) {
    if (w->kind == EX_BINARY && w->op == OP_AND) return each(ctx, s, sl, w->a, scope) && each(ctx, s, sl, w->b, scope);
    if (w->kind != EX_EXISTS || w->negated) return true;
    if (!check_unrun(ctx, w)) return false;
    return !turn(ctx, s, sl, w) || bind_scoped(w, scope, ctx->err);
}

bool exists_as_in(EvalCtx *ctx, Select *s, const SourceList *sl, const BindScope *scope) {
    if (s->exists_tried || !has_exists(s->where)) return true;
    if (((const Db *)ctx->db)->dry || eval_kept(ctx) != ctx->arena) return true; /* (what is made here has to stay) */
    s->exists_tried = true;
    bool large = false;
    for (int i = 0; i < sl->n; i++) large = large || sl->src[i].t->rows.len >= LARGE_TABLE_ROWS;
    return !large || each(ctx, s, sl, s->where, scope);
}
