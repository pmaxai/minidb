#include "nearcap.h"
#include "aggregate.h"
#include "ast_copy.h"
#include "cold.h"
#include "pragma.h"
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

/* Values that a query of one column, or two (each: a row's), gave. */
typedef struct Got {
    VEC(Value) v;
    int each;
    Arena *a;
} Got;

static bool got_begin(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static bool got_row(RowSink *k, const Value *vals) {
    Got *g = k->ud;
    for (int i = 0; i < g->each; i++) vec_push(&g->v, value_copy(g->a, vals[i]));
    return true;
}

static Expr *number(Arena *a, int64_t n) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_LITERAL, .lit = v_int(n)};
    return e;
}

static Expr *also(Arena *a, const Expr *x, Expr *y) {
    if (!x) return y;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = (Expr *)x, .b = y, .off = y->off, .end = y->end};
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

/* The first so many values of e, a query of x's table alone; ids: and the
 * rowids. */
static bool ask(EvalCtx *ctx, const FromItem *items, const End *x, Expr *e, bool sorted, bool ids, int64_t most, Got *g) {
    Arena *a = ctx->arena;
    Select *q = select_alone(a, &items[x->k], x->own ? ast_copy_expr(a, x->own, NULL, NULL) : NULL);
    q->cols = arena_alloc(a, sizeof *q->cols * 2);
    q->cols[0] = (ResultCol){e, NULL, "x"};
    q->ncols = 1;
    if (ids) {
        Expr *id = arena_alloc(a, sizeof *id);
        *id = (Expr){.kind = EX_COLUMN, .name = "rowid", .star = -1};
        q->cols[q->ncols++] = (ResultCol){id, NULL, "id"};
    }
    g->each = q->ncols;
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
        if (!ask(ctx, items, to, e, true, false, most, &g) || !g.v.len) least = -1;
        else if (nulls && g.v.items[0].type == VT_NULL) least = -1;
        else if ((int64_t)g.v.len < most) continue;
        else if (g.v.items[g.v.len - 1].type == VT_REAL) least = fmin(least, g.v.items[g.v.len - 1].u.r);
    }
    vec_free(&g.v);
    return least;
}

/* The same for every one of the few vectors, exactly: its nearest rows, so that
 * all pairs below the distance are known, and *in: `to` is among them. sure > 0: so many of each vector's own nearest
 * have to be among them instead, whatever comes after. */
static double known_pairs(EvalCtx *ctx, const SourceList *sl, const FromItem *items, const Expr *dist, const End *to, const Got *from, int64_t most, int64_t sure, bool nulls, Expr **in) {
    enum { MOST_IDS = 5000 };
    Arena *a = ctx->arena;
    double least = INFINITY;
    Got g = {0}, all = {.a = a};
    if (from->v.len * (size_t)most > MOST_IDS) return -1;
    const double target = vector_recall();
    vector_recall_set(1); /* (a search that may miss some does not know them) */
    for (size_t i = 0; i < from->v.len && least >= 0; i++) {
        Expr *e = distance_to(a, dist, vector_of(a, to), from->v.items[i]);
        if (!ask(ctx, items, to, e, true, true, most, &g) || !g.v.len) least = -1;
        else if (nulls && g.v.items[0].type == VT_NULL) least = -1;
        else if (sure && (int64_t)(g.v.len / 2) == most && !(g.v.items[2 * sure - 2].u.r < g.v.items[g.v.len - 2].u.r)) least = -1; /* (others may be as near) */
        for (size_t j = 0; j < g.v.len; j += 2) {
            if (g.v.items[j].type != VT_REAL) continue;
            vec_push(&all.v, g.v.items[j]);
            vec_push(&all.v, g.v.items[j + 1]);
            if (j + 2 == g.v.len && (int64_t)(g.v.len / 2) == most) least = fmin(least, g.v.items[j].u.r);
        }
    }
    vector_recall_set(target);
    if (sure && least >= 0) least = INFINITY;
    if (least >= 0 && (sure || isfinite(least))) {
        Expr *id = arena_alloc(a, sizeof *id), *x = arena_alloc(a, sizeof *x), *lit = arena_alloc(a, sizeof *lit * (all.v.len / 2 + 1));
        *id = (Expr){.kind = EX_COLUMN, .name = "rowid", .col = sl->src[to->k].base + to->t->ncols, .aff = AFF_INTEGER, .bound = true, .off = dist->off, .end = dist->end};
        *x = (Expr){.kind = EX_IN, .a = id, .args = arena_alloc(a, sizeof *x->args * (all.v.len / 2 + 1)), .in = arena_alloc(a, sizeof *x->in), .off = dist->off, .end = dist->end, .bound = true};
        for (size_t i = 0; i < all.v.len; i += 2) {
            if (!(all.v.items[i].u.r < least)) continue;
            lit[x->nargs] = (Expr){.kind = EX_LITERAL, .lit = all.v.items[i + 1], .konst = true, .bound = true, .off = dist->off, .end = dist->end};
            x->args[x->nargs] = &lit[x->nargs];
            x->nargs++;
        }
        bind_collation(x);
        *in = x;
        if (!x->nargs) least = -1;
    }
    vec_free(&g.v);
    vec_free(&all.v);
    return least;
}

double share_kept(const EvalCtx *outside, const Source *src, const Expr *own) {
    enum { LOOKS = 128 };
    const Table *t = src->t;
    if (own && t->origin && !t->rows.len) return cold_share(outside, t, own);
    if (!own || t->origin || t->stream || t->gen || !t->rows.len) return 1;
    EvalCtx ctx = *outside;
    size_t n = 0, kept = 0;
    for (size_t i = 0; i < t->rows.len; i += t->rows.len / LOOKS + 1, n++) {
        Value v;
        ctx.row = t->rows.items[i]->vals;
        ctx.rowid = t->rows.items[i]->rowid;
        kept += eval_quiet(&ctx, own, &v) && value_truth(v) == 1;
    }
    return ((double)kept + 0.5) / (double)(n + 1);
}

bool near_capped_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done) {
    const Db *db = ctx->db;
    const SourceList *sl = r->sl;
    *done = false;
    if (sl->n < 2 || ctx->parent || s->correlated || db->dry || db->plan || limit <= 0 || limit > MOST_ROWS || offset > MOST_ROWS - limit || !s->norder || !r->ref || s->distinct || r->wins.len || r->embeds) return true;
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
    const bool cold[2] = {end[0].t->origin && !end[0].t->norowid, end[1].t->origin && !end[1].t->norowid}; /* (stand-ins) */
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
    double share = 1; /* … of the near ones that the other tables leave */
    for (int k = 0; k < sl->n; k++) {
        if (k != end[0].k && k != end[1].k && !sc.fills[k]) share *= share_kept(ctx, &sl->src[k], access_own_plain(&sc, k));
    }
    if (share < 0.05) return true; /* (the join finds few by their keys) */
    const bool nulls = s->order[0].nulls ? s->order[0].nulls == 1 : !s->order[0].desc;
    Got few = {0};
    int near = -1;
    for (int i = 0; i < 2 && near < 0; i++) {
        if (rows[1 - i] < LARGE || (!end[i].own && rows[i] > FEW_VECTORS)) continue;
        if (!ask(ctx, s->from, &end[i], vector_of(ctx->arena, &end[i]), false, false, FEW_VECTORS + 1, &few) || few.v.len > FEW_VECTORS || !few.v.len) continue;
        near = 1 - i;
        for (size_t j = 0; j < few.v.len; j++) {
            if (nulls && !reaches(ctx, score.in, few.v.items[j])) near = -1;
        }
    }
    const Expr *where = s->where;
    FromItem *outer = near >= 0 ? &s->from[end[1 - near].k] : NULL, *known = near >= 0 ? &s->from[end[near].k] : NULL;
    const bool was = outer && outer->leads, led = known && known->leads;
    if (outer) outer->leads = true; /* (the few first, whatever SQLite does) */
    bool ok = true;
    RowHold h;
    row_hold(&h, sink, ctx->arena, r->ncols);
    for (int64_t most = 4 * (limit + offset) + 32; near >= 0 && ok && !*done && most < (int64_t)rows[near] / 8; most *= 8) {
        Expr *in = NULL;
        double cap = end[near].t->norowid ? -1 : known_pairs(ctx, sl, s->from, score.in, &end[near], &few, most, 0, nulls, &in);
        if (cap < 0 && !cold[near]) cap = horizon(ctx, s->from, score.in, &end[near], &few, most, nulls);
        if (cap < 0 || !isfinite(cap)) break;
        Expr *below = arena_alloc(ctx->arena, sizeof *below), *num = arena_alloc(ctx->arena, sizeof *num);
        *num = (Expr){.kind = EX_LITERAL, .lit = v_real(cap), .konst = true, .off = e->off, .end = e->end};
        *below = (Expr){.kind = EX_BINARY, .op = OP_LT, .a = (Expr *)score.in, .b = num, .off = e->off, .end = e->end};
        s->where = also(ctx->arena, where, in ? also(ctx->arena, in, below) : below);
        known->leads = led || (in && !cold[near]); /* (they are looked up, not searched for once more) */
        outer->leads = !known->leads;
        s->capped = true;
        h.rows.len = 0;
        ok = ready_rows(s, r, ctx, limit, offset, &h.sink);
        *done = ok && (int64_t)h.rows.len == limit;
        if (ok && !*done) cold_unfill(&sc); /* (another cap, other rows) */
    }
    s->where = (Expr *)where;
    s->capped = false;
    if (outer) outer->leads = was, known->leads = led;
    vec_free(&few.v);
    if (*done) return row_hold_give(&h);
    row_hold_free(&h);
    *done = !ok;
    return ok;
}

const Expr *near_partners(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need) {
    enum { SPARE = 8 };
    const Db *db = ctx->db;
    const OrderTerm *o = &need->by[need->npart];
    const Expr *d = o->e;
    if (sl->n != 2 || need->ties || need->nby != need->npart + 1 || ctx->parent || s->correlated || db->dry || db->plan || o->desc || o->nulls == 2) return s->where;
    End end[2];
    if (d->kind != EX_FUNC || d->nargs != 2 || !end_of(sl, s->from, d->args[0], &end[0]) || !end_of(sl, s->from, d->args[1], &end[1]) || end[0].k == end[1].k) return s->where;
    for (int i = 0; i < 2; i++) {
        const End *to = &end[i];
        End *of = &end[1 - i];
        int out;
        if (!to->t->origin || to->t->norowid || table_rows(to->t) < LARGE || !nearest_one_row_each(sl, of->k, need->by, need->npart)) continue;
        Scan sc;
        scan_init(&sc, sl, s->from, ctx);
        if (sc.rj || sc.fills[1]) return s->where;
        access_terms(&sc, s->where);
        if (!nearest_apart(&sc, to->k, &out)) return s->where;
        for (int j = 0; j < 2; j++) {
            end[j].own = select_alone_terms(&sc, end[j].k);
            if (!end[j].own && access_own_terms(&sc, end[j].k)) return s->where;
        }
        Got few = {0};
        Expr *in = NULL;
        const int64_t sure = need->each + out, most = sure + SPARE;
        bool ok = (of->own || table_rows(of->t) <= FEW_VECTORS) && ask(ctx, s->from, of, vector_of(ctx->arena, of), false, false, FEW_VECTORS + 1, &few) && few.v.len && few.v.len <= FEW_VECTORS;
        for (size_t j = 0; ok && j < few.v.len; j++) ok = reaches(ctx, d, few.v.items[j]);
        ok = ok && known_pairs(ctx, sl, s->from, d, to, &few, most, sure, true, &in) >= 0;
        vec_free(&few.v);
        cold_unfill(&sc);
        return ok ? also(ctx->arena, s->where, in) : s->where;
    }
    return s->where;
}
