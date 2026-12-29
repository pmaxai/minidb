#include "groupbest.h"
#include "aggregate.h"
#include "cold.h"
#include "groupcap.h"
#include "nearcap.h"
#include "rowhold.h"

#include <string.h>

enum { LARGE = ROWS_FROM(4096), MOST_GROUPS = 1000 };

bool expr_names_distance(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC && e->name && ascii_casecmp_n(e->name, strlen(e->name) < 13 ? strlen(e->name) : 13, "vec_distance_", 13) == 0) return true;
    if (expr_names_distance(e->a) || expr_names_distance(e->b) || expr_names_distance(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (expr_names_distance(e->args[i])) return true;
    }
    return false;
}

/* … or the rank of a keyword search, as far as names tell. */
static bool names_rank(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FTS_AUX || ((e->kind == EX_COLUMN || e->kind == EX_FUNC) && e->name && ascii_casecmp_n(e->name, strlen(e->name), e->kind == EX_FUNC ? "bm25" : "rank", 4) == 0)) return true;
    if (names_rank(e->a) || names_rank(e->b) || names_rank(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (names_rank(e->args[i])) return true;
    }
    return false;
}

static bool asks(const Expr *e) { return expr_names_distance(e) || names_rank(e); }

/* Does it ask for a distance or a rank? */
static bool asks_nearest(const Select *s, const ReadySelect *r) {
    bool any = asks(s->having);
    for (int i = 0; i < r->ncols && !any; i++) any = asks(r->rcs[i].e);
    for (int i = 0; i < s->norder && !any; i++) any = r->ref[i] < 0 && asks(s->order[i].e);
    return any;
}

static bool is_rank(const Expr *e) { return e->kind == EX_FTS_AUX && (e->fts_fn == FTS_FN_BM25 || e->fts_fn == FTS_FN_RANK); }

bool best_takes_nearest(EvalCtx *ctx, const SourceList *sl, const Expr *call) {
    Score x;
    const AggKind kind = aggregate_kind(call);
    if ((kind != AGG_MIN && kind != AGG_MAX) || call->nargs != 1 || call->agg_filter || call->distinct || call->nagg_order || call->agg_out) return false;
    return score_of(ctx, call->args[0], &x) && !x.agg && x.down == (kind == AGG_MAX) && (is_rank(x.in) || distance_of_large(sl, x.in));
}

bool distance_of_large(const SourceList *sl, const Expr *d) {
    if (d->kind != EX_FUNC) return false;
    for (int i = 0; i < d->nargs; i++) {
        const Expr *v = d->args[i];
        const int k = v->kind == EX_COLUMN && !v->depth && v->col >= 0 ? access_src_of_col(sl, v->col) : -1;
        const Table *t = k >= 0 ? sl->src[k].t : NULL;
        if (t && (table_cold(t) ? t->root_rows : table_rows(t)) >= LARGE) return true;
    }
    return false;
}

Expr *best_also(Arena *a, Expr *x, Expr *y) {
    if (!x || !y) return x ? x : y;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = OP_AND, .off = x->off, .end = x->end, .a = x, .b = y, .bound = true};
    return e;
}

/* The bounds on `best` among the terms of w, for the rows; the other terms:
 * *rest. */
static Expr *caps_of(EvalCtx *ctx, Expr *w, const Expr *best, Expr **rest) {
    Arena *a = eval_kept(ctx);
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        Expr *l = caps_of(ctx, w->a, best, rest);
        return best_also(a, l, caps_of(ctx, w->b, best, rest));
    }
    if (w->kind == EX_BINARY && w->op >= OP_LT && w->op <= OP_GE && !w->rown && w->a->konst != w->b->konst) {
        const bool turned = w->a->konst;
        const Expr *of = turned ? w->b : w->a;
        const OpKind op = !turned ? w->op : w->op == OP_LT ? OP_GT : w->op == OP_LE ? OP_GE : w->op == OP_GT ? OP_LT : OP_LE;
        Score x;
        Value c;
        double below;
        if (score_of(ctx, of, &x) && x.agg && expr_same(x.agg, best) && eval_quiet(ctx, turned ? w->a : w->b, &c) && (c.type == VT_INT || c.type == VT_REAL) &&
            score_below(&x, op, c.type == VT_INT ? (double)c.u.i : c.u.r, &below)) {
            Expr *row = arena_alloc(a, sizeof *row);
            *row = *w;
            *(turned ? &row->b : &row->a) = (Expr *)score_per_row(a, of, x.agg);
            return row;
        }
    }
    *rest = best_also(a, *rest, w);
    return NULL;
}

/* A GROUP BY term that is a column as it stands. */
static Expr *key_column(const Select *s) {
    for (int i = 0; i < s->ngroup; i++) {
        if (s->group[i]->kind == EX_COLUMN && !s->group[i]->depth) return s->group[i];
    }
    return NULL;
}

Expr *best_key_in(Arena *a, Expr *key, const RowHold *h, size_t n) {
    Expr *in = arena_alloc(a, sizeof *in), *lit = arena_alloc(a, sizeof *lit * (n + 1));
    *in = (Expr){.kind = EX_IN, .a = key, .args = arena_alloc(a, sizeof *in->args * (n + 1)), .off = key->off, .end = key->end, .bound = true};
    for (size_t i = 0; i < n; i++) {
        lit[i] = (Expr){.kind = EX_LITERAL, .lit = h->rows.items[i][0], .konst = true, .bound = true, .off = key->off, .end = key->end};
        in->args[in->nargs++] = &lit[i];
    }
    bind_collation(in);
    return in;
}

Select *best_copy(Arena *a, const Select *s, Expr *where) {
    Select *q = arena_alloc(a, sizeof *q);
    *q = *s;
    q->where = where;
    q->ready = NULL;
    q->plan = NULL;
    q->colset = NULL;
    q->next = NULL;
    q->by_row = false;
    return q;
}

typedef struct Best {
    Select *s;
    ReadySelect *r;
    EvalCtx *ctx;
    int64_t limit, offset;
    Expr *key, *by; /* a GROUP BY column, and the first term of ORDER BY */
    Expr *cap;      /* HAVING's bounds on it, for the rows, */
    bool more;      /* … and there are other terms */
} Best;

/* The keys of the first so many groups, best first: false, with *ok false or
 * no search for them. */
static bool first_keys(const Best *b, int64_t most, RowHold *h, bool *ok) {
    Arena *a = b->ctx->arena;
    Select *q = best_copy(a, b->s, best_also(a, b->s->where, b->cap));
    ResultCol *rcs = arena_alloc(a, sizeof *rcs * 2);
    int *ref = arena_alloc(a, sizeof *ref);
    rcs[0] = (ResultCol){b->key, NULL, "key"};
    rcs[1] = (ResultCol){b->by, NULL, "best"};
    ref[0] = 1;
    q->having = NULL;
    q->norder = 1;
    q->best_only = true;
    ReadySelect r = *b->r;
    r.of = q;
    r.rcs = rcs;
    r.ncols = 2;
    r.ref = ref;
    EvalCtx ctx = *b->ctx;
    ctx.sel = q;
    bool done = false;
    *ok = r.sl->n < 2 || near_capped_rows(q, &r, &ctx, most, 0, &h->sink, &done);
    if (*ok && !done) {
        Pins pins = {0};
        if (r.pins) pin_vectors(&ctx, r.sl, q, rcs, 2, &pins);
        *ok = grouped_near(q, r.sl, rcs, 2, ref, &ctx, &r.wins, most, 0, &h->sink, &done);
        unpin_vectors(&pins);
    }
    Scan sc;
    scan_init(&sc, r.sl, q->from, &ctx);
    cold_unfill(&sc); /* (the next run wants other rows) */
    return *ok && done;
}

/* Does the group come before all that were left out, whose best is `last` or
 * comes after it? */
static Expr *before(const Best *b, Value last) {
    Arena *a = b->ctx->arena;
    const OrderTerm *o = &b->s->order[0];
    Expr *k = arena_alloc(a, sizeof *k), *w = arena_alloc(a, sizeof *w);
    *k = (Expr){.kind = EX_LITERAL, .lit = last, .konst = true, .bound = true, .off = b->by->off, .end = b->by->end};
    *w = (Expr){.kind = EX_BINARY, .op = o->desc ? OP_GT : OP_LT, .a = b->by, .b = k, .bound = true, .off = b->by->off, .end = b->by->end};
    if (o->nulls ? o->nulls != 1 : o->desc) return w;
    Expr *null = arena_alloc(a, sizeof *null), *is = arena_alloc(a, sizeof *is), *either = arena_alloc(a, sizeof *either);
    *null = (Expr){.kind = EX_LITERAL, .lit = v_null(), .konst = true, .bound = true, .off = b->by->off, .end = b->by->end};
    *is = (Expr){.kind = EX_BINARY, .op = OP_IS, .a = b->by, .b = null, .bound = true, .off = b->by->off, .end = b->by->end};
    *either = (Expr){.kind = EX_BINARY, .op = OP_OR, .a = w, .b = is, .bound = true, .off = b->by->off, .end = b->by->end};
    return either;
}

/* The groups of the best keys; *done unless they are too few: *got. */
static bool of_keys(const Best *b, const RowHold *keys, size_t n, bool all, RowSink *sink, bool *done, size_t *got) {
    Arena *a = b->ctx->arena;
    Select *q = best_copy(a, b->s, best_also(a, best_key_in(a, b->key, keys, n), b->s->where));
    ReadySelect r = *b->r;
    r.of = q;
    EvalCtx ctx = *b->ctx;
    ctx.sel = q;
    if (all || !b->more) {
        *done = true;
        return ready_rows(q, &r, &ctx, b->limit, b->offset, sink);
    }
    RowHold h;
    row_hold(&h, sink, a, r.ncols);
    q->having = best_also(a, before(b, keys->rows.items[keys->rows.len - 1][1]), q->having); /* (a key has other groups, too, and HAVING drops some) */
    const bool ok = ready_rows(q, &r, &ctx, b->limit, b->offset, &h.sink);
    if (ok && (int64_t)h.rows.len == b->limit) return *done = true, row_hold_give(&h);
    *got = h.rows.len;
    row_hold_free(&h);
    Scan sc;
    scan_init(&sc, r.sl, q->from, &ctx);
    cold_unfill(&sc);
    *done = !ok;
    return ok;
}

static bool by_keys(const Best *b, RowSink *sink, bool *done) {
    const int64_t wanted = b->limit + b->offset;
    bool ok = true;
    size_t got = 0;
    for (int64_t most = wanted + 8, more; ok && !*done && most <= MOST_GROUPS + 8; most = more) {
        RowHold h;
        row_hold(&h, sink, b->ctx->arena, 2);
        if (!first_keys(b, most, &h, &ok)) {
            row_hold_free(&h);
            break;
        }
        size_t n = h.rows.len;
        const bool all = (int64_t)n < most;
        const Value *last = n ? h.rows.items[n - 1] : NULL;
        while (!all && n && value_compare(h.rows.items[n - 1][1], last[1]) == 0) n--; /* (others may be as good) */
        bool none = false;
        for (size_t i = 0; i < n; i++) none = none || h.rows.items[i][0].type == VT_NULL;
        const bool enough = all || (int64_t)n >= wanted;
        if (enough && !none) ok = of_keys(b, &h, n, all, sink, done, &got);
        more = enough ? most * 2 * wanted / (int64_t)(got + 1) : most * 8; /* (as many of them passed HAVING) */
        if (more < most * 4) more = most * 4;
        row_hold_free(&h);
        if (none) break;
    }
    *done = *done || !ok;
    return ok;
}

bool best_groups(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done) {
    const Db *db = ctx->db;
    *done = false;
    if (!r->grouped || !s->ngroup || !r->ref || s->outer_aggs || db->dry || db->plan || !asks_nearest(s, r)) return true;
    ExprList calls = {0};
    if (!group_bind(s, r->sl, r->rcs, r->ncols, r->ref, ctx, &calls)) return *done = true, false;
    const Expr *by = !s->norder ? NULL : r->ref[0] >= 0 ? r->rcs[r->ref[0]].e : s->order[0].e, *best = NULL;
    Score x;
    const bool sorted = by && score_of(ctx, by, &x) && x.agg && x.down == s->order[0].desc && best_takes_nearest(ctx, r->sl, x.agg);
    if (sorted) best = x.agg;
    for (size_t i = 0; i < calls.len && !best; i++) {
        if (best_takes_nearest(ctx, r->sl, calls.items[i])) best = calls.items[i];
    }
    bool alone = best != NULL;
    for (size_t i = 0; i < calls.len && alone; i++) alone = expr_same(calls.items[i], best);
    vec_free(&calls);
    if (!best) return true;
    Expr *rest = NULL, *cap = s->having ? caps_of(ctx, s->having, best, &rest) : NULL;
    if (alone) {
        if (cap) {
            s->where = best_also(eval_kept(ctx), s->where, cap);
            s->having = rest;
            s->by_row = false; /* (cap is not known) */
        }
        /* (without the first ones only by a LIMIT, which rounds of the nearest rows find) */
        const int64_t most = sorted && limit >= 0 && limit < INT64_MAX - offset ? limit + offset : INT64_MAX;
        FewGroups few = {.key = s->group[0], .score = best->args[0], .down = aggregate_kind(best) == AGG_MAX, .each = 1, .most = most};
        Expr *near = s->ngroup == 1 && !s->distinct && !r->wins.len ? few_groups_cap(s, r->sl, ctx, &few) : NULL;
        if (few.few && most != INT64_MAX) limit = offset ? INT64_MAX - offset : -1; /* (all of them: no rounds to find the first ones) */
        else if (!near) return true;
        Select *q = best_copy(ctx->arena, s, best_also(ctx->arena, s->where, near));
        ReadySelect rq = *r;
        rq.of = q;
        EvalCtx inner = *ctx;
        inner.sel = q;
        *done = true;
        return ready_rows(q, &rq, &inner, limit, offset, sink);
    }
    Best b = {.s = s, .r = r, .ctx = ctx, .limit = limit, .offset = offset, .key = key_column(s), .by = (Expr *)by, .cap = cap, .more = rest != NULL};
    if (!sorted || !b.key || ctx->parent || s->correlated || s->distinct || r->wins.len || limit < 1 || limit > MOST_GROUPS || offset > MOST_GROUPS - limit) return true;
    if (few_groups_there(s, r->sl, ctx, b.key, 4 * (limit + offset))) return true; /* (rows of a good part of all groups) */
    return by_keys(&b, sink, done);
}

bool best_no_ties(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, RowSink *sink) {
    const int by = r->ref[0];
    RowHold h;
    row_hold(&h, sink, ctx->arena, r->ncols);
    if (!select_rows(s, r, ctx, limit + 1, 0, &h.sink)) {
        row_hold_free(&h);
        return false;
    }
    if ((int64_t)h.rows.len > limit) {
        const Value last = h.rows.items[limit][by];
        while (h.rows.len && value_compare(h.rows.items[h.rows.len - 1][by], last) == 0) h.rows.len--;
        *s->rn_cut = true;
    }
    return row_hold_give(&h);
}
