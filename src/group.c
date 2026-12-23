/* GROUP BY and aggregates. */
#include "select_int.h"
#include "colindex.h"

#include <string.h>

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

typedef struct Group {
    const Value *row;
    Value *buf;   /* copy of the shared wide row (joins) */
    int64_t rowid;
    AggState *states;
    Value *key;   /* the GROUP BY values */
} Group;

/* e reads no column of the query's tables (a constant for the planner). */
static bool no_columns(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_COLUMN || e->sub) return false;
    if (!no_columns(e->a) || !no_columns(e->b) || !no_columns(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!no_columns(e->args[i])) return false;
    }
    return true;
}

/* The column (≥ 0, or -1 the rowid) of e when it is a plain column of the
 * one table; -2 otherwise. */
static int plain_col(const Expr *e, const Table *t) {
    if (e->kind != EX_COLUMN || e->depth != 0) return -2;
    return e->col < 0 || e->col == t->ipk ? -1 : e->col;
}

/* Column c is the rowid or leads an index or key of t. */
static bool col_indexed(const Table *t, int c) {
    if (c < 0) return true;
    for (size_t i = 0; i < t->keys.len; i++) {
        if (t->keys.items[i].cols[0] == c) return true;
    }
    for (size_t i = 0; i < t->indexes.len; i++) {
        if (t->indexes.items[i].cols[0] == c) return true;
    }
    return false;
}

/* WHERE's AND chain, per column (index c + 1, 0 = the rowid): bit 1 an
 * equality or IN list, 2 a lower bound, 4 an upper bound against values
 * that read no column. */
static void where_bounds(const Expr *w, const Table *t, uint8_t *b) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        where_bounds(w->a, t, b);
        where_bounds(w->b, t, b);
        return;
    }
    if (w->kind == EX_IN && !w->negated && !w->sub) {
        int c = plain_col(w->a, t);
        bool k = true;
        for (int i = 0; i < w->nargs && k; i++) k = no_columns(w->args[i]);
        if (c >= -1 && k) b[c + 1] |= 1;
        return;
    }
    if (w->kind == EX_BETWEEN && !w->negated) {
        int c = plain_col(w->a, t);
        if (c >= -1 && no_columns(w->b) && no_columns(w->c)) b[c + 1] |= 6;
        return;
    }
    if (w->kind != EX_BINARY) return;
    int op = w->op, c = plain_col(w->a, t);
    const Expr *k = w->b;
    if (c < -1) { /* constant op column */
        c = plain_col(w->b, t);
        k = w->a;
        op = op == OP_LT ? OP_GT : op == OP_GT ? OP_LT : op == OP_LE ? OP_GE : op == OP_GE ? OP_LE : op;
    }
    if (c < -1 || !no_columns(k)) return;
    if (op == OP_EQ) b[c + 1] |= 1;
    else if (op == OP_GT || op == OP_GE) b[c + 1] |= 2;
    else if (op == OP_LT || op == OP_LE) b[c + 1] |= 4;
}

/* Whether SQLite would group by walking an index (or the rowid) instead
 * of sorting: one table, GROUP BY one of its columns that is the rowid or
 * leads an index or key. Without statistics SQLite takes WHERE's
 * equality, IN or two-sided range on an indexed column (or the rowid)
 * over that walk (seen with 3.53 at 100 to 100k rows; a one-sided range
 * loses to it): then the groups come from a sorter, unless that column
 * is the GROUP BY column. */
static bool group_by_index(const Select *s, const SourceList *sl, Arena *a) {
    if (sl->n != 1 || s->ngroup != 1) return false;
    const Expr *g = s->group[0];
    if (g->kind != EX_COLUMN || g->depth != 0) return false;
    const Table *t = sl->src[0].t;
    int gc = plain_col(g, t);
    if (gc < -1 || !col_indexed(t, gc)) return false;
    uint8_t *b = arena_alloc(a, (size_t)t->ncols + 1);
    where_bounds(s->where, t, b);
    if ((b[gc + 1] & 1) || (b[gc + 1] & 6) == 6) return true;
    for (int c = -1; c < t->ncols; c++) {
        if (c != gc && ((b[c + 1] & 1) || (b[c + 1] & 6) == 6) && col_indexed(t, c)) return false;
    }
    return true;
}

/* SQLite sorts the rows into groups, so groups come out in ascending
 * GROUP BY order (NULLs first) when nothing else orders them; keys are
 * distinct, so an unstable sort is enough. With one GROUP BY term, a
 * sorter, and ORDER BY one DESC term, SQLite's groups come in descending
 * order (seen with 3.53: ties of `GROUP BY k ORDER BY count(*) DESC` come
 * last k first), so they are reversed then. */
typedef struct GroupOrder {
    int n;
    const int *coll; /* per term (NULL: all BINARY) */
} GroupOrder;

static int group_cmp(const void *a, const void *b, void *arg) {
    const GroupOrder *go = arg;
    const Value *x = ((const Group *)a)->key, *y = ((const Group *)b)->key;
    for (int i = 0; i < go->n; i++) {
        bool xn = x[i].type == VT_NULL, yn = y[i].type == VT_NULL;
        if (xn || yn) {
            if (xn != yn) return xn ? -1 : 1;
            continue;
        }
        int c = go->coll && go->coll[i] ? value_compare_coll(x[i], y[i], go->coll[i]) : value_compare(x[i], y[i]);
        if (c) return c;
    }
    return 0;
}

/* All aggregates are min() or max() of the rowid. */
static bool rowid_ends(Expr *const *calls, const AggKind *kinds, int n, int ipk) {
    for (int i = 0; i < n; i++) {
        const Expr *x = calls[i]->nargs == 1 ? calls[i]->args[0] : NULL;
        if ((kinds[i] != AGG_MIN && kinds[i] != AGG_MAX) || !x || x->kind != EX_COLUMN || x->depth != 0 ||
            (x->col != -1 && x->col != ipk)) {
            return false;
        }
    }
    return n > 0;
}

/* A column of the query's tables read outside aggregate calls, other than
 * the GROUP BY columns. */
static bool bare_column(const Expr *e, const Select *s) {
    if (!e || aggregate_kind(e) != AGG_NONE) return false;
    if (e->kind == EX_COLUMN && e->depth == 0) {
        for (int i = 0; i < s->ngroup; i++) {
            if (s->group[i]->kind == EX_COLUMN && s->group[i]->depth == 0 && s->group[i]->col == e->col) return false;
        }
        return true;
    }
    if (e->kind == EX_STAR || e->sub) return true;
    if (bare_column(e->a, s) || bare_column(e->b, s) || bare_column(e->c, s)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (bare_column(e->args[i], s)) return true;
    }
    return false;
}

static bool reads_bare(const Select *s, const ResultCol *rcs, int ncols, const int *ref) {
    bool bare = bare_column(s->having, s);
    for (int i = 0; i < ncols; i++) bare = bare || bare_column(rcs[i].e, s);
    for (int i = 0; i < s->norder; i++) bare = bare || (ref[i] < 0 && bare_column(s->order[i].e, s));
    return bare;
}

/* The only aggregate is min() or max() of a column whose order the scan
 * can follow (the rowid, or an index; no index narrowed it for WHERE, or
 * the same one with a range): as in SQLite, the scan goes in that order
 * (max: backwards), and the first row with a value is the answer. That
 * also decides which of several equal rows gives the other columns (bare),
 * so the index is made then; else only one that is there is used, and
 * WHERE is left to the faster ways of a whole scan. */
static bool scan_to_end(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, bool bare) {
    if (!nagg || s->ngroup || (kinds[0] != AGG_MIN && kinds[0] != AGG_MAX) || sc->sl->n != 1 || sc->done || sc->failed) return false;
    const Expr *x = calls[0]->nargs == 1 ? calls[0]->args[0] : NULL;
    if (!x) return false;
    Table *t = sc->sl->src[0].t;
    if (x->kind != EX_COLUMN || x->depth != 0 || x->coll) { /* (an index on the expression, or with the collation) */
        if (nagg > 1 || calls[0]->agg_filter || t->rows.len < 64 || !scan_order_index(sc, s->where, &x, 1, bare)) return false;
        if (kinds[0] == AGG_MAX) scan_reverse(sc);
        return true;
    }
    for (int i = 0; i < nagg; i++) { /* (max(a), max(a) is one) */
        const Expr *y = calls[i]->nargs == 1 ? calls[i]->args[0] : NULL;
        if (kinds[i] != kinds[0] || calls[i]->agg_filter || !y || y->kind != EX_COLUMN || y->col != x->col || y->depth != 0) return false;
    }
    if (t->stream || t->gen || t->origin || (t->rows.len < 64 && !bare)) return false;
    const bool rowid = x->col == -1 || x->col == t->ipk;
    if (!sc->narrowed && s->where) { /* (an index that finds the rows, too) */
        sc->only_used = true;
        const bool found = scan_order_index(sc, s->where, &x, 1, bare);
        sc->only_used = false;
        if (found) {
            if (kinds[0] == AGG_MAX) scan_reverse(sc);
            return true;
        }
    }
    if (!sc->narrowed) {
        if (s->where && !bare) return false;
        if (!rowid) {
            if (bare && colidx_of(t, x->col)) colidx_build_now(t, x->col);
            if (!scan_index_order(sc, x->col)) return false;
        }
    }
    if (!scan_sorted_by(sc, &x->col, 1) && !(sc->ix_n > 16 && scan_order_index(sc, s->where, &x, 1, false))) return false;
    if (kinds[0] == AGG_MAX) scan_reverse(sc);
    return true;
}

/* GROUP BY a column that SQLite walks an index for (group_by_index): the
 * rows of a group then come in the index's order, or backwards for ORDER
 * BY that column DESC. Followed when it shows: a bare column or an
 * aggregate that depends on the order, over an index of several columns
 * or backwards. */
static void group_walk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, const AggKind *kinds, int nagg,
                       bool bare, Arena *a) {
    if (s->ngroup != 1 || sc->sl->n != 1 || sc->done || sc->failed) return;
    for (int i = 0; i < nagg; i++) bare = bare || kinds[i] == AGG_GROUP_CONCAT;
    const Expr *g = s->group[0];
    Table *t = sc->sl->src[0].t;
    if (!bare || g->kind != EX_COLUMN || g->depth != 0 || g->coll || t->stream || t->gen || t->origin || !group_by_index(s, sc->sl, a)) return;
    bool back = false;
    if (s->norder == 1 && s->order[0].desc) {
        const Expr *o = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
        back = o->kind == EX_COLUMN && o->depth == 0 && o->col == g->col;
    }
    if (g->col == -1 || g->col == t->ipk || !colidx_of(t, g->col)) return;
    const TableKey *k = colidx_of(t, g->col);
    if (!k || (k->n < 2 && !back)) return;
    if (!sc->narrowed) {
        colidx_build_now(t, g->col);
        if (!scan_index_order(sc, g->col)) return;
    } else if (!sc->covering) {
        scan_by_key(sc, k); /* (SQLite leaves a one-sided range on another index alone) */
    } else if (!sc->ix_key || sc->ix_key[0] != g->col) {
        return;
    }
    if (back) scan_reverse(sc);
}

/* GROUP BY plain columns, ordered by them (or not at all), with a LIMIT:
 * the rows come in that order, so the first groups are the answer
 * (scan_first_keys). */
static bool groups_first(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t keep) {
    if (!s->ngroup || s->having || s->norder > s->ngroup) return false;
    const bool desc = s->norder && s->order[0].desc;
    if (desc && s->norder < s->ngroup) return false; /* (ties would come backwards) */
    for (int i = 0; i < s->norder; i++) {
        const Expr *o = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e, *g = s->group[i];
        if (s->order[i].desc != desc || s->order[i].nulls || o->kind != EX_COLUMN || g->kind != EX_COLUMN || o->depth || g->depth ||
            o->col != g->col || o->coll) {
            return false;
        }
    }
    return scan_first_keys(sc, (const Expr *const *)s->group, s->ngroup, desc, keep, s->where);
}

/* GROUP BY … ORDER BY min(distance) LIMIT k (or max(1 - distance) DESC,
 * score.c), and SELECT min(distance) FROM …: groups from the nearest rows
 * alone (jointopk.c). A group's nearest row is among them if any of its
 * rows is, so k groups are the answer if there are as many. */
typedef struct Nearest {
    size_t take;   /* so many rows (0: as many as seems right) */
    bool again;    /* too few groups in them: take more */
    bool off;      /* not that kind of query, or no use */
} Nearest;

static bool nearest_scan(Nearest *near, Scan *sc, Select *s, const ResultCol *rcs, const int *ref, Expr *const *calls,
                         const AggKind *kinds, int nagg, int64_t most, bool *all) {
    JoinTopk j;
    if (!s->ngroup && !nagg) return false;
    const Expr *e = !s->ngroup ? calls[0] : ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    OrderTerm by = s->ngroup ? s->order[0] : (OrderTerm){.e = (Expr *)e, .desc = kinds[0] == AGG_MAX, .nulls = 2};
    Score all_of, each;
    if (!score_of(sc->ctx, e, &all_of) || !all_of.agg || all_of.down != by.desc) return false;
    const Expr *arg = all_of.agg->args[0];
    if (!score_of(sc->ctx, arg, &each)) return false;
    for (int i = 0; i < nagg; i++) { /* (each takes the group's nearest row) */
        if (kinds[i] != (each.down ? AGG_MAX : AGG_MIN) || calls[i]->nargs != 1 || !same_score(sc, calls[i]->args[0], arg)) return false;
    }
    if (!join_topk_plan(&j, sc, score_per_row(sc->ctx->arena, e, all_of.agg), &by, most)) return false;
    j.exact = true;
    if (near->take) j.take = near->take;
    near->take = j.take;
    /* (a row without a distance does not make its group the first one) */
    const bool ok = j.take <= j.rows / 8 && join_topk_round(&j, sc, s, all) && (*all || !j.nones);
    s->near_all = s->correlated && ok && *all;
    return ok;
}

static bool grouped(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                    ExprList *wins, int64_t limit, int64_t offset, RowSink *sink, Nearest *near);

/* Is a result column the min() or max() of a distance's score? */
static bool best_distance(const ResultCol *rcs, int ncols, EvalCtx *ctx) {
    for (int i = 0; i < ncols; i++) {
        const Expr *e = rcs[i].e;
        Score sc;
        while ((e->kind == EX_BINARY || e->kind == EX_UNARY) && e->a) e = e->a->konst && e->b ? e->b : e->a;
        if (e->kind != EX_FUNC || e->win || e->nargs != 1 || (aggregate_kind(e) != AGG_MIN && aggregate_kind(e) != AGG_MAX)) continue;
        if (e->args[0]->kind != EX_COLUMN && score_of(ctx, e->args[0], &sc)) return true;
    }
    return false;
}

bool select_grouped(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                    ExprList *wins, int64_t limit, int64_t offset, RowSink *sink) {
    Nearest near = {0};
    near.off = s->near_all || (s->ngroup ? limit < 1 || limit >= INT64_MAX - offset || !s->norder : !limit || !best_distance(rcs, ncols, ctx)) || s->having ||
               s->distinct || wins->len;
    while (!near.off) {
        near.again = false;
        const bool ok = grouped(s, sl, rcs, ncols, ref, ctx, wins, limit, offset, sink, &near);
        if (!ok || !near.again) return ok;
        near.take *= 8;
    }
    return grouped(s, sl, rcs, ncols, ref, ctx, wins, limit, offset, sink, NULL);
}

static bool grouped(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                    ExprList *wins, int64_t limit, int64_t offset, RowSink *sink, Nearest *near) {
    Arena *a = ctx->arena;
    DbError *err = ctx->err;
    ExprList calls = {0};
    for (int i = 0; i < ncols; i++) collect_aggs(rcs[i].e, &calls);
    collect_aggs(s->having, &calls);
    for (int i = 0; i < s->norder; i++) {
        if (ref[i] < 0) collect_aggs(s->order[i].e, &calls);
    }
    if (s->outer_aggs) {
        for (int i = 0; i < ncols; i++) agg_pull(rcs[i].e, &calls, a);
        agg_pull(s->having, &calls, a);
        for (int i = 0; i < s->norder; i++) {
            if (ref[i] < 0) agg_pull(s->order[i].e, &calls, a);
        }
    }
    for (size_t i = 0; i < calls.len; i++) { /* sum(count(*)): as SQLite's prepare */
        const Expr *c = calls.items[i], *in = NULL;
        for (int j = 0; j < c->nargs && !in; j++) in = agg_find(c->args[j]);
        for (int j = 0; j < c->nagg_order && !in; j++) in = agg_find(c->agg_order[j].e);
        if (in) {
            vec_free(&calls);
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
                vec_free(&calls);
                return db_error(err, "syntax_error", s->group[i]->off,
                                "%d%s GROUP BY term out of range - should be between 1 and %d", i + 1, nth(i), ncols);
            }
            *core = *rcs[num - 1].e; /* the bound result expression (as an alias) */
        } else if (!bind_scoped(s->group[i], &scope, err)) {
            vec_free(&calls);
            return false;
        }
        if (has_aggregate(s->group[i])) {
            vec_free(&calls);
            db_error(err, "misuse_of_aggregate", s->group[i]->off,
                     "aggregate functions are not allowed in the GROUP BY clause");
            db_error_hint(err, "aggregates are allowed in the SELECT list, HAVING and ORDER BY");
            return false;
        }
    }
    if (!bind_scoped(s->having, &scope, err)) {
        vec_free(&calls);
        return false;
    }
    int nagg = (int)calls.len;
    AggKind *kinds = arena_alloc(a, sizeof(AggKind) * (size_t)(nagg + 1));
    for (int i = 0; i < nagg; i++) kinds[i] = aggregate_kind(calls.items[i]);

    int bare_agg = -1;
    for (int i = 0; i < nagg; i++) {
        if (kinds[i] == AGG_MIN || kinds[i] == AGG_MAX) bare_agg = i;
    }
    VEC(Group) groups = {0};
    HashMap index;
    hm_init(&index, false);
    StrBuf key;
    sb_init(&key);
    /* one group term with an integer value (or an integral real, as
     * distinct_key folds it): an open-addressing map of the number
     * instead of a byte key */
    size_t icap = 0, iused = 0;
    int64_t *ikeys = NULL;
    uint32_t *igrp = NULL; /* group + 1, 0 = empty */
    Value *gvals = arena_alloc(a, sizeof(Value) * (size_t)(s->ngroup + 1));
    /* collations of the GROUP BY terms (texts equal under them group together) */
    int *gcoll = arena_alloc(a, sizeof(int) * (size_t)(s->ngroup + 1));
    Value *kvals = arena_alloc(a, sizeof(Value) * (size_t)(s->ngroup + 1));
    bool any_coll = false;
    for (int i = 0; i < s->ngroup; i++) any_coll |= (gcoll[i] = expr_collation(s->group[i])) != 0;
    bool ok = true;
    bool wide = sl->n > 1;
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    sc.can_stream = !wins->len;
    sc.end_rows = !wins->len && !s->ngroup && sl->n == 1 && rowid_ends(calls.items, kinds, nagg, sl->src[0].t->ipk);
    const int64_t most = limit > INT64_MAX - offset ? INT64_MAX : limit + offset;
    bool near_all = false;
    if (near && !nearest_scan(near, &sc, s, rcs, ref, calls.items, kinds, nagg, s->ngroup ? most : 1, &near_all)) {
        near->off = near->again = true;
        vec_free(&calls);
        hm_free(&index);
        sb_free(&key);
        return !sc.failed;
    }
    const bool bare = reads_bare(s, rcs, ncols, ref);
    if (nagg == 1 && !wins->len && !s->ngroup && sl->n == 1 && (kinds[0] == AGG_MAX || kinds[0] == AGG_MIN) &&
        calls.items[0]->args[0]->kind == EX_COLUMN && !calls.items[0]->args[0]->depth && calls.items[0]->args[0]->col >= 0) {
        sc.first_rows = 1; /* (the rows with the greatest value, or the smallest that is one) */
        sc.last_rows = kinds[0] == AGG_MAX;
        sc.order_by = calls.items[0]->args[0]->col;
        sc.order_coll = expr_collation(calls.items[0]->args[0]);
        sc.order_nulls = !sc.last_rows;
    }
    if (!near) scan_narrow(&sc, s->where);
    if (!near) scan_covering(&sc, s);
    const bool one_end = !wins->len && !near && scan_to_end(&sc, s, calls.items, kinds, nagg, bare);
    if (!near) group_walk(&sc, s, rcs, ref, kinds, nagg, bare, a);
    const bool first_groups = !near && !wins->len && !any_coll && limit > 0 && most < INT64_MAX && groups_first(&sc, s, rcs, ref, most);
    const bool counts = !wins->len && !near && scan_counts(&sc, s, rcs, ncols, ref, calls.items, kinds, nagg);
    const Table *streamed = sl->n == 1 && sl->src[0].t->stream ? sl->src[0].t : NULL; /* (its rows do not stay) */
    if (!wins->len && !one_end && !first_groups && !near) { /* aggregates of a whole slice from column copies */
        AggState *states = arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1));
        size_t rowpos;
        bool any;
        if (agg_scan_copies(&sc, s, calls.items, kinds, nagg, bare_agg, states, &rowpos, &any, &ok) && ok && any) {
            const Row *r = sl->src[0].t->rows.items[rowpos];
            Group ng = {.row = r->vals, .rowid = r->rowid, .states = states};
            ng.key = arena_alloc_raw(a, sizeof(Value));
            vec_push(&groups, ng);
        }
        GroupOut *go;
        size_t ngo;
        if (s->ngroup >= 1 && ok && !sc.done && !any_coll &&
            group_scan_copies(&sc, s, calls.items, kinds, nagg, bare_agg, a, &go, &ngo, &ok)) {
            const Table *t = sl->src[0].t;
            for (size_t g = 0; g < ngo; g++) {
                const Row *r = t->rows.items[go[g].rowpos];
                Group ng = {.row = r->vals, .rowid = r->rowid, .states = go[g].states};
                ng.key = arena_alloc_raw(a, sizeof(Value) * 2);
                ng.key[0] = go[g].key;
                ng.key[1] = go[g].key2;
                vec_push(&groups, ng);
            }
            free(go);
        }
    }
    while (ok && scan_next(&sc, &ok)) {
        bool keep = true;
        if (!sc.exact) ok = where_ok(ctx, s->where, &keep);
        if (!ok || !keep) continue;
        for (int i = 0; i < s->ngroup && ok; i++) ok = eval_expr(ctx, s->group[i], &gvals[i]);
        if (!ok) break;
        void *slot = NULL;
        size_t g = 0, islot = 0;
        bool fresh = false, found = false, as_int = false;
        int64_t iv = 0;
        if (s->ngroup == 1 && !any_coll) {
            Value v = gvals[0];
            if (v.type == VT_INT) as_int = true, iv = v.u.i;
            else if (v.type == VT_REAL && v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0 &&
                     (double)(int64_t)v.u.r == v.u.r) {
                as_int = true, iv = (int64_t)v.u.r;
            }
        }
        if (as_int) {
            if (iused * 2 >= icap) { /* grow (load ≤ 1/2) */
                size_t ncap = icap ? icap * 2 : 64;
                int64_t *nk = xmalloc(sizeof(int64_t) * ncap);
                uint32_t *ng = xcalloc(ncap, sizeof(uint32_t));
                for (size_t i = 0; i < icap; i++) {
                    if (!igrp[i]) continue;
                    size_t j = (size_t)(((uint64_t)ikeys[i] * 0x9E3779B97F4A7C15ull) >> 32) & (ncap - 1);
                    while (ng[j]) j = (j + 1) & (ncap - 1);
                    nk[j] = ikeys[i];
                    ng[j] = igrp[i];
                }
                free(ikeys);
                free(igrp);
                ikeys = nk;
                igrp = ng;
                icap = ncap;
            }
            islot = (size_t)(((uint64_t)iv * 0x9E3779B97F4A7C15ull) >> 32) & (icap - 1);
            while (igrp[islot] && ikeys[islot] != iv) islot = (islot + 1) & (icap - 1);
            if (igrp[islot]) found = true, g = igrp[islot] - 1;
        } else if (s->ngroup == 0) { /* one group: no key */
            if (groups.len) found = true, g = 0;
        } else if (any_coll) { /* equal under the terms' collations: one group */
            for (int i = 0; i < s->ngroup; i++) kvals[i] = value_coll_key(a, gvals[i], gcoll[i]);
            distinct_key(&key, kvals, s->ngroup);
            if (hm_get(&index, key.buf, key.len, &slot)) found = true, g = (size_t)(uintptr_t)slot - 1;
        } else {
            distinct_key(&key, gvals, s->ngroup);
            if (hm_get(&index, key.buf, key.len, &slot)) found = true, g = (size_t)(uintptr_t)slot - 1;
        }
        if (!found) {
            if (first_groups && (int64_t)groups.len >= most) break; /* (the groups before it are complete) */
            fresh = true;
            Group ng = {0};
            ng.states = arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1));
            if (wide || streamed) ng.buf = arena_alloc_raw(a, sizeof(Value) * (size_t)(sl->width + 1));
            ng.key = arena_alloc_raw(a, sizeof(Value) * (size_t)(s->ngroup + 1));
            memcpy(ng.key, gvals, sizeof(Value) * (size_t)s->ngroup);
            vec_push(&groups, ng);
            g = groups.len - 1;
            if (as_int) {
                ikeys[islot] = iv;
                igrp[islot] = (uint32_t)(g + 1);
                iused++;
            } else if (s->ngroup) {
                hm_put(&index, key.buf, key.len, (void *)(uintptr_t)(g + 1));
            }
        }
        AggState *gst = groups.items[g].states;
        for (int i = 0; i < nagg; i++) {
            const int64_t before = gst[i].count;
            if (!agg_step(&gst[i], kinds[i], calls.items[i], ctx)) {
                ok = false;
                break;
            }
            if (counts && sc.alike > 1 && (kinds[i] == AGG_COUNT_STAR || (kinds[i] == AGG_COUNT && !calls.items[i]->distinct))) {
                gst[i].count += (gst[i].count - before) * (int64_t)(sc.alike - 1);
            }
        }
        /* Bare columns as in SQLite: the group's first row, or with min()/
         * max() the row where the last of them last took a new value. */
        if (fresh || (bare_agg >= 0 && groups.items[g].states[bare_agg].hit)) {
            if (wide || streamed) {
                memcpy(groups.items[g].buf, ctx->row, sizeof(Value) * (size_t)(wide ? sl->width : streamed->ncols));
                groups.items[g].row = groups.items[g].buf;
            } else {
                groups.items[g].row = ctx->row;
            }
            groups.items[g].rowid = ctx->rowid;
        }
        if (one_end) { /* (NULLs come first: before the smallest value, after the largest) */
            Value v = v_null();
            if (!sc.reverse && !eval_expr(ctx, calls.items[0]->args[0], &v)) {
                ok = false;
                break;
            }
            if (sc.reverse || v.type != VT_NULL) break;
        }
    }
    sb_free(&key);
    hm_free(&index);
    free(ikeys);
    free(igrp);
    if (near && ok && !near_all && (int64_t)groups.len < (s->ngroup ? most : 1)) {
        for (size_t g = 0; g < groups.len; g++) {
            for (int i = 0; i < nagg; i++) agg_free(&groups.items[g].states[i]);
        }
        vec_free(&groups);
        vec_free(&calls);
        near->again = true;
        return true;
    }
    if (s->ngroup && !first_groups) plan_note(ctx->db, "USE HASH TABLE FOR GROUP BY, GROUPS SORTED BY KEY");
    if (ok && s->ngroup && groups.len > 1) {
        GroupOrder go = {s->ngroup, any_coll ? gcoll : NULL};
        sort_with(groups.items, groups.len, sizeof *groups.items, group_cmp, &go);
        if (s->ngroup == 1 && s->norder == 1 && s->order[0].desc && !group_by_index(s, sl, a)) {
            for (size_t i = 0, j = groups.len - 1; i < j; i++, j--) {
                Group tmp = groups.items[i];
                groups.items[i] = groups.items[j];
                groups.items[j] = tmp;
            }
        }
    }
    if (ok && s->ngroup == 0 && groups.len == 0 && !((Db *)ctx->db)->dry) {
        Group ng = {0};
        ng.states = arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1));
        int width = sl->n == 1 ? sl->src[0].t->ncols : sl->width;
        if (sl->n) ng.row = arena_alloc(a, sizeof(Value) * (size_t)(width + 1)); /* all NULL */
        vec_push(&groups, ng);
    }
    Collector c;
    collector_init(&c, s, rcs, ncols, ref, ctx, limit, offset);
    WinRows wrows = {0};
    Value *agg_vals = arena_alloc(a, sizeof(Value) * (size_t)(nagg + 1));
    for (size_t g = 0; g < groups.len && ok; g++) {
        Group *gr = &groups.items[g];
        for (int i = 0; i < nagg && ok; i++) ok = agg_final(&gr->states[i], kinds[i], calls.items[i], ctx, &agg_vals[i]);
        if (!ok) break;
        ctx->row = gr->row;
        ctx->rowid = gr->rowid;
        ctx->agg_vals = agg_vals;
        bool keep;
        ok = where_ok(ctx, s->having, &keep);
        if (ok && keep && wins->len) {
            Value *copy = arena_alloc_raw(a, sizeof(Value) * (size_t)(nagg + 1));
            memcpy(copy, agg_vals, sizeof(Value) * (size_t)nagg);
            vec_push(&wrows, ((WinRow){gr->row, gr->rowid, copy}));
        } else if (ok && keep) {
            ok = collect_row(&c);
        }
        ctx->agg_vals = NULL;
    }
    if (ok && wins->len) ok = window_finish(s, rcs, ncols, ref, ctx, wins, wrows.items, wrows.len, limit, offset, sink);
    else if (ok) ok = collector_finish(&c, limit, offset, sink);
    collector_free(&c);
    vec_free(&wrows);
    for (size_t g = 0; g < groups.len; g++) {
        for (int i = 0; i < nagg; i++) agg_free(&groups.items[g].states[i]);
    }
    vec_free(&groups);
    vec_free(&calls);
    return ok;
}
