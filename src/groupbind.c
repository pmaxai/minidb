/* The terms of a grouped query: its aggregates found, GROUP BY and HAVING
 * bound. */
#include "select_int.h"
#include "fold_int.h"

bool has_aggregate(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC && e->win) {
        for (int i = 0; i < e->win->npart; i++) {
            if (has_aggregate(e->win->part[i])) return true;
        }
        for (int i = 0; i < e->win->norder; i++) {
            if (has_aggregate(e->win->order[i].e)) return true;
        }
        for (int i = 0; i < e->nargs; i++) {
            if (has_aggregate(e->args[i])) return true;
        }
        return false;
    }
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) return !e->agg_out;
    if (has_aggregate(e->a) || has_aggregate(e->b) || has_aggregate(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_aggregate(e->args[i])) return true;
    }
    return false;
}

static void collect_aggs(Expr *e, ExprList *calls) {
    if (!e) return;
    if (e->kind == EX_FUNC && e->win) {
        for (int i = 0; i < e->win->npart; i++) collect_aggs(e->win->part[i], calls);
        for (int i = 0; i < e->win->norder; i++) collect_aggs(e->win->order[i].e, calls);
        for (int i = 0; i < e->nargs; i++) collect_aggs(e->args[i], calls);
        return;
    }
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) {
        if (e->agg_out) return;
        vec_push(calls, e);
        e->agg = (int)calls->len;
        return;
    }
    collect_aggs(e->a, calls);
    collect_aggs(e->b, calls);
    collect_aggs(e->c, calls);
    for (int i = 0; i < e->nargs; i++) collect_aggs(e->args[i], calls);
}

bool group_bind(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, const int *ref, EvalCtx *ctx, ExprList *calls) {
    Arena *a = ctx->arena;
    DbError *err = ctx->err;
    for (int i = 0; i < ncols; i++) collect_aggs(rcs[i].e, calls);
    collect_aggs(s->having, calls);
    for (int i = 0; i < s->norder; i++) {
        if (ref[i] < 0) collect_aggs(s->order[i].e, calls);
    }
    if (s->outer_aggs) {
        for (int i = 0; i < ncols; i++) agg_pull(rcs[i].e, calls, a);
        agg_pull(s->having, calls, a);
        for (int i = 0; i < s->norder; i++) {
            if (ref[i] < 0) agg_pull(s->order[i].e, calls, a);
        }
    }
    for (size_t i = 0; i < calls->len; i++) { /* sum(count(*)): as SQLite's prepare */
        const Expr *c = calls->items[i], *in = NULL;
        for (int j = 0; j < c->nargs && !in; j++) in = agg_find(c->args[j]);
        for (int j = 0; j < c->nagg_order && !in; j++) in = agg_find(c->agg_order[j].e);
        if (in) {
            vec_free(calls);
            db_error(err, "misuse_of_aggregate", in->off, "misuse of aggregate function %s()", in->name);
            db_error_hint(err, "an aggregate cannot take another aggregate; aggregate a subquery's result instead");
            return false;
        }
    }
    BindScope scope = {sl, rcs, ncols, ctx->parent, s};
    for (int i = 0; i < s->ngroup; i++) {
        int64_t num;
        Expr *core = s->group[i]; /* (GROUP BY 2 COLLATE NOCASE: the COLLATE stays on top) */
        while (core->kind == EX_COLLATE && core->a) core = core->a;
        if (term_number(core, &num)) { /* GROUP BY 2: the second result column, as SQLite */
            if (num < 1 || num > ncols) {
                vec_free(calls);
                return db_error(err, "syntax_error", s->group[i]->off,
                                "%d%s GROUP BY term out of range - should be between 1 and %d", i + 1, nth(i), ncols);
            }
            *core = *rcs[num - 1].e; /* the bound result expression (as an alias) */
        } else if (!bind_scoped(s->group[i], &scope, err)) {
            vec_free(calls);
            return false;
        }
        fold_no_number(core); /* (nor is it one the next time it is bound) */
        if (has_aggregate(s->group[i])) {
            vec_free(calls);
            db_error(err, "misuse_of_aggregate", s->group[i]->off,
                     "aggregate functions are not allowed in the GROUP BY clause");
            db_error_hint(err, "aggregates are allowed in the SELECT list, HAVING and ORDER BY");
            return false;
        }
    }
    if (bind_scoped(s->having, &scope, err)) return true;
    vec_free(calls);
    return false;
}
