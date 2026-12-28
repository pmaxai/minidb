#include "nearcap.h"
#include "aggregate.h"
#include "ast_copy.h"
#include "cold.h"
#include "rowhold.h"

#include <math.h>
#include <string.h>

enum { FEW_VECTORS = 64, ASKED = 8, MOST_ROWS = 1000, LARGE = ROWS_FROM(4096) };

/* One side of the distance. */
typedef struct End {
    int k, col;
    const Table *t;
    const Expr *own; /* what its table has to say on its own (a copy, rebased), or NULL */
} End;

/* Are all aggregates in e that one? */
static bool one_aggregate(const Expr *e, const Expr *agg) {
    if (!e || e == agg) return true;
    if (e->sub || e->win) return false;
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) return agg && expr_alike(e, agg);
    if (!one_aggregate(e->a, agg) || !one_aggregate(e->b, agg) || !one_aggregate(e->c, agg)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!one_aggregate(e->args[i], agg)) return false;
    }
    return true;
}

static bool end_of(const SourceList *sl, const FromItem *items, const Expr *v, End *x) {
    const int k = v->kind == EX_COLUMN && !v->depth && v->col >= 0 ? access_src_of_col(sl, v->col) : -1;
    if (k < 0) return false;
    const Source *src = &sl->src[k];
    const FromItem *it = &items[k];
    const Table *t = src->t;
    *x = (End){.k = k, .col = access_level_col(sl, k, v), .t = t};
    return x->col >= 0 && x->col < t->ncols && t->cols[x->col].vec_dims > 0 && !src->lateral && !t->stream && !t->gen && !t->auto_index &&
           it->name && !it->sub && !it->is_func && !it->names;
}

/* Does w leave nearly all rows, as far as one can tell? Then a search does
 * without it. */
static bool mild(const Expr *w) {
    if (w->kind != EX_BINARY) return false;
    return w->op == OP_AND ? mild(w->a) && mild(w->b) : w->op == OP_NE || w->op == OP_ISNOT;
}

typedef struct Got {
    VEC(Value) v;
    Arena *a;
} Got;

static bool got_begin(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static bool got_row(RowSink *k, const Value *vals) {
    Got *g = k->ud;
    vec_push(&g->v, value_copy(g->a, vals[0]));
    return true;
}

static Expr *number(Arena *a, int64_t n) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_LITERAL, .lit = v_int(n)};
    return e;
}

static Expr *vector_of(Arena *a, const End *x) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_COLUMN, .name = x->t->cols[x->col].name, .star = x->col + 1};
    return e;
}

/* dist between x (NULL: the same) and the vector v. */
static Expr *distance_to(Arena *a, const Expr *dist, Expr *x, Value v) {
    Expr *e = arena_alloc(a, sizeof *e), *q = arena_alloc(a, sizeof *q);
    *q = (Expr){.kind = EX_LITERAL, .lit = v};
    *e = (Expr){.kind = EX_FUNC, .name = dist->name, .fdef = dist->fdef, .nargs = 2, .args = arena_alloc(a, sizeof(Expr *) * 2)};
    e->args[0] = x ? x : q;
    e->args[1] = q;
    return e;
}

/* Has v a distance to other vectors (by the cosine one without a direction has none)? */
static bool reaches(EvalCtx *ctx, const Expr *dist, Value v) {
    Value d;
    return v.type == VT_VECTOR && eval_quiet(ctx, distance_to(ctx->arena, dist, NULL, v), &d) && d.type == VT_REAL;
}

/* The first so many values of e, a query of x's table alone. */
static bool ask(EvalCtx *ctx, const FromItem *items, const End *x, Expr *e, bool sorted, int64_t most, Got *g) {
    Arena *a = ctx->arena;
    Select *q = select_alone(a, &items[x->k], x->own ? ast_copy_expr(a, x->own, NULL, NULL) : NULL);
    q->cols = arena_alloc(a, sizeof *q->cols);
    q->cols[0] = (ResultCol){e, NULL, "x"};
    q->ncols = 1;
    q->limit = number(a, most);
    if (sorted) {
        q->order = arena_alloc(a, sizeof *q->order);
        q->order[0].e = number(a, 1);
        q->norder = 1;
    }
    DbError scratch = {0};
    g->v.len = 0;
    g->a = a;
    RowSink sink = {.begin = got_begin, .row = got_row, .ud = g, .err = &scratch};
    return run_select(ctx->db, q, &sink, &scratch, NULL) && !scratch.set;
}

/* The distance of the `most`th row of `to` from one of the first few vectors
 * of `from`; nulls: a row without a distance matters. -1: not to be said. */
static double horizon(EvalCtx *ctx, const FromItem *items, const Expr *dist, const End *to, const Got *from, int64_t most, bool nulls) {
    double least = INFINITY;
    Got g = {0};
    for (size_t i = 0; i < from->v.len && i < ASKED && least >= 0; i++) {
        Expr *e = distance_to(ctx->arena, dist, vector_of(ctx->arena, to), from->v.items[i]);
        if (!ask(ctx, items, to, e, true, most, &g) || !g.v.len) least = -1;
        else if (nulls && g.v.items[0].type == VT_NULL) least = -1;
        else if ((int64_t)g.v.len < most) continue;
        else if (g.v.items[g.v.len - 1].type == VT_REAL) least = fmin(least, g.v.items[g.v.len - 1].u.r);
    }
    vec_free(&g.v);
    return least;
}

bool near_capped_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done) {
    const Db *db = ctx->db;
    const SourceList *sl = r->sl;
    *done = false;
    if (sl->n < 2 || ctx->parent || s->correlated || db->dry || db->plan || limit <= 0 || limit + offset > MOST_ROWS || !s->norder || !r->ref || s->distinct || r->wins.len || r->embeds) return true;
    const Expr *e = r->ref[0] >= 0 ? r->rcs[r->ref[0]].e : s->order[0].e;
    Score score;
    if (!score_of(ctx, e, &score) || !score.agg != !r->grouped || score.down != s->order[0].desc || score.in->kind != EX_FUNC || score.in->nargs != 2) return true;
    for (int i = 0; i < score.n; i++) {
        if (score.step[i].op == OP_NONE) return true; /* (round() makes some beyond the cap equal to one before it) */
    }
    if (score.agg) {
        if ((aggregate_kind(score.agg) == AGG_MAX) != score.down || score.agg->agg_filter || score.agg->distinct || !one_aggregate(s->having, score.agg)) return true;
        for (int i = 0; i < r->ncols; i++) {
            if (!one_aggregate(r->rcs[i].e, score.agg)) return true;
        }
        for (int i = 0; i < s->norder; i++) {
            if (!one_aggregate(s->order[i].e, score.agg)) return true;
        }
    }
    End end[2];
    if (!end_of(sl, s->from, score.in->args[0], &end[0]) || !end_of(sl, s->from, score.in->args[1], &end[1]) || end[0].k == end[1].k) return true;
    const size_t rows[2] = {table_rows(end[0].t), table_rows(end[1].t)};
    if (rows[0] < LARGE && rows[1] < LARGE) return true;
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    if (sc.rj) return true;
    for (int k = 1; k < sl->n; k++) {
        if (sc.fills[k] && (k == end[0].k || k == end[1].k)) return true;
    }
    access_terms(&sc, s->where);
    for (int i = 0; i < 2; i++) {
        const Expr *own = select_alone_terms(&sc, end[i].k);
        end[i].own = own && !mild(own) ? own : NULL;
    }
    const bool nulls = s->order[0].nulls ? s->order[0].nulls == 1 : !s->order[0].desc;
    Got few = {0};
    int near = -1;
    for (int i = 0; i < 2 && near < 0; i++) {
        if (rows[1 - i] < LARGE || (!end[i].own && rows[i] > FEW_VECTORS)) continue;
        if (!ask(ctx, s->from, &end[i], vector_of(ctx->arena, &end[i]), false, FEW_VECTORS + 1, &few) || few.v.len > FEW_VECTORS || !few.v.len) continue;
        near = 1 - i;
        for (size_t j = 0; j < few.v.len; j++) {
            if (nulls && !reaches(ctx, score.in, few.v.items[j])) near = -1;
        }
    }
    const Expr *where = s->where;
    FromItem *outer = near >= 0 ? &s->from[end[1 - near].k] : NULL;
    const bool was = outer && outer->leads;
    if (outer) outer->leads = true; /* (the few first, whatever SQLite does) */
    bool ok = true;
    RowHold h;
    row_hold(&h, sink, ctx->arena, r->ncols);
    for (int64_t most = 4 * (limit + offset) + 32; near >= 0 && ok && !*done && most < (int64_t)rows[near] / 8; most *= 8) {
        const double cap = horizon(ctx, s->from, score.in, &end[near], &few, most, nulls);
        if (cap < 0 || !isfinite(cap)) break;
        Expr *below = arena_alloc(ctx->arena, sizeof *below), *num = arena_alloc(ctx->arena, sizeof *num);
        *num = (Expr){.kind = EX_LITERAL, .lit = v_real(cap), .konst = true, .off = e->off, .end = e->end};
        *below = (Expr){.kind = EX_BINARY, .op = OP_LT, .a = (Expr *)score.in, .b = num, .off = e->off, .end = e->end};
        if (where) {
            Expr *both = arena_alloc(ctx->arena, sizeof *both);
            *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = (Expr *)where, .b = below, .off = e->off, .end = e->end};
            below = both;
        }
        s->where = below;
        s->capped = true;
        h.rows.len = 0;
        ok = ready_rows(s, r, ctx, limit, offset, &h.sink);
        *done = ok && (int64_t)h.rows.len == limit;
        if (ok && !*done) cold_anew(&sc); /* (another cap, other rows) */
    }
    s->where = (Expr *)where;
    s->capped = false;
    if (outer) outer->leads = was;
    vec_free(&few.v);
    if (*done) return row_hold_give(&h);
    row_hold_free(&h);
    *done = !ok;
    return ok;
}
