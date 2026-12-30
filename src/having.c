/* HAVING's terms that read nothing but GROUP BY terms: they hold for all
 * rows of a group or for none. A comparison of a column goes to WHERE,
 * where an index or the columns' copies find its rows (k = 17 of 200,000
 * rows: 1.8 ms -> 10 us); others cost more per row than per group (k % 3
 * = 2: 6 ms against 1), so they stay, but before the aggregates' results
 * are made. SQLite moves all of them, which shows: sum() over a group that
 * such a term drops cannot overflow. */
#include "eval.h"
#include "exec_int.h"
#include "functions.h"
#include "select_int.h"

/* x and y, alike by their names, read the same columns, and give the same
 * for the same row. */
static bool same_cols(const Expr *x, const Expr *y) {
    if (!x) return true;
    if (x->kind == EX_COLUMN && (x->col != y->col || x->depth != y->depth)) return false;
    if (x->kind == EX_FUNC && aggregate_kind(x) == AGG_NONE && (!x->fdef || x->fdef->nondet)) return false;
    if (!same_cols(x->a, y->a) || !same_cols(x->b, y->b) || !same_cols(x->c, y->c)) return false;
    for (int i = 0; i < x->nargs; i++) {
        if (!same_cols(x->args[i], y->args[i])) return false;
    }
    return true;
}

bool expr_same(const Expr *x, const Expr *y) { return expr_alike(x, y) && same_cols(x, y); }

static bool windows_in(const Expr *e) {
    if (!e) return false;
    if (e->win || windows_in(e->a) || windows_in(e->b) || windows_in(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (windows_in(e->args[i])) return true;
    }
    return false;
}

bool expr_same_windows(const Expr *x, const Expr *y) {
    if (!x || !y) return x == y;
    if (!windows_in(x) || !windows_in(y)) return expr_same(x, y);
    if (!x->win != !y->win || x->nargs != y->nargs) return false;
    Expr p = *x, q = *y;
    if (x->win) {
        p.win = q.win = NULL;
        if (!expr_alike(&p, &q) || !window_same(x, y)) return false;
        for (int i = 0; i < x->nargs; i++) {
            if (!same_cols(x->args[i], y->args[i])) return false;
        }
        return true;
    }
    p.a = p.b = p.c = q.a = q.b = q.c = NULL; /* (what stands over them alone) */
    p.nargs = q.nargs = 0;
    if (!expr_alike(&p, &q) || !expr_same_windows(x->a, y->a) || !expr_same_windows(x->b, y->b) || !expr_same_windows(x->c, y->c)) return false;
    for (int i = 0; i < x->nargs; i++) {
        if (!expr_same_windows(x->args[i], y->args[i])) return false;
    }
    return true;
}

/* e is a GROUP BY term (a BINARY one: others put different values into a
 * group). */
static bool is_key(const Expr *e, const Select *s) {
    for (int i = 0; i < s->ngroup; i++) {
        const Expr *g = s->group[i];
        if (g->kind != e->kind || expr_collation(g)) continue;
        if (g->kind == EX_COLUMN ? g->depth == e->depth && g->col == e->col : expr_same(e, g)) return true;
    }
    return false;
}

static bool of_keys(const Expr *e, const Select *s) {
    if (!e || is_key(e, s)) return true;
    if (e->sub || e->win || e->rown || e->nagg_order) return false;
    switch (e->kind) {
    case EX_COLUMN: return e->depth > 0;
    case EX_STAR: case EX_MATCH: case EX_FTS_AUX: case EX_ROW: case EX_ROWCMP: return false;
    case EX_FUNC:
        if (aggregate_kind(e) != AGG_NONE || !e->fdef || e->fdef->nondet) return false;
        break;
    default: break;
    }
    if (!of_keys(e->a, s) || !of_keys(e->b, s) || !of_keys(e->c, s)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!of_keys(e->args[i], s)) return false;
    }
    return true;
}

/* A comparison of a column with something that is the same for all rows,
 * as indexes and column copies (scan.c) take them. */
static bool finds_rows(const Expr *e) {
    const Expr *x = e->a, *y = e->b;
    switch (e->kind) {
    case EX_BINARY:
        if ((e->op < OP_EQ || e->op > OP_GE || e->op == OP_NE || e->op == OP_ISNOT) && e->op != OP_IS) return false;
        if (x->kind != EX_COLUMN || x->depth) x = e->b, y = e->a;
        return x->kind == EX_COLUMN && !x->depth && (y->konst || y->kind == EX_LITERAL || (y->kind == EX_COLUMN && y->depth));
    case EX_BETWEEN: case EX_IN: return !e->negated && x->kind == EX_COLUMN && !x->depth && x->aff != AFF_NONE;
    default: return false;
    }
}

static Expr *both(Arena *a, Expr *x, Expr *y) {
    if (!x || !y) return x ? x : y;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = OP_AND, .off = x->off, .end = x->end, .a = x, .b = y};
    return e;
}

/* e's terms: into s->where (in front: terms with subqueries stand last
 * there; true if there is one), *keys and *rest. */
static bool sort_out(const EvalCtx *ctx, Select *s, Expr *e, Expr **keys, Expr **rest) {
    Arena *a = ctx->arena;
    if (e->kind == EX_BINARY && e->op == OP_AND) {
        const bool l = sort_out(ctx, s, e->a, keys, rest), r = sort_out(ctx, s, e->b, keys, rest);
        return l || r;
    }
    if (!of_keys(e, s)) {
        *rest = both(a, *rest, e);
    } else if (finds_rows(e)) {
        s->where = both(eval_kept(ctx), e, s->where);
        s->by_row = false; /* (e is not known) */
        return true;
    } else {
        *keys = both(a, *keys, e);
    }
    return false;
}

/* x AND y, whose ANDs are to stay while the statement runs. */
static Expr *copy_ands(Arena *a, Expr *x, Expr *y) {
    if (x && x->kind == EX_BINARY && x->op == OP_AND) x = copy_ands(a, x->a, x->b);
    if (y && y->kind == EX_BINARY && y->op == OP_AND) y = copy_ands(a, y->a, y->b);
    return both(a, x, y);
}

void having_split(const EvalCtx *ctx, Select *s, Expr **keys, Expr **rest) {
    *keys = NULL;
    *rest = s->having;
    if (!s->having || !s->ngroup || s->outer_aggs) return;
    *rest = NULL;
    if (sort_out(ctx, s, s->having, keys, rest)) s->having = copy_ands(eval_kept(ctx), *keys, *rest);
}
