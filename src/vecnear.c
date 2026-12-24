/* Rows under a distance: WHERE vec_distance_*(col, q) < number (or a score of
 * it over one) without ORDER BY … LIMIT, for one table, and as a join level
 * whose q comes from the rows before it. Found through the index or the
 * clusters of the column (the lists that reach that near), else by the
 * bounds of its int8 copy, else by all distances. The conditions are tested
 * on what is found as ever. */
#include "colcache.h"
#include "functions.h"
#include "pragma.h"
#include "util.h"
#include "vcache.h"
#include "vecscan.h"
#include "vector.h"

#include <math.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* w is `vec_distance_*(column, constant) < number` (or <=, or turned
 * round, or of a score: 1 - distance > number) on source src: true for no
 * distance above `below`, and for all below one that passes. */
typedef struct DistanceCap {
    int metric, col;
    Value q;
    double below;
} DistanceCap;

static bool distance_cap(EvalCtx *ctx, const Source *src, const Expr *w, DistanceCap *out) {
    if (w->kind != EX_BINARY || w->op < OP_LT || w->op > OP_GE || w->a->konst == w->b->konst) return false;
    const bool turned = w->a->konst;
    const Expr *d = turned ? w->b : w->a, *c = turned ? w->a : w->b, *qe;
    const OpKind op = !turned ? w->op : w->op == OP_LT ? OP_GT : w->op == OP_LE ? OP_GE : w->op == OP_GT ? OP_LT : OP_LE;
    Value v;
    Score s;
    if (!score_of(ctx, d, &s) || s.agg || !vec_distance_term(s.in, src, &out->metric, &out->col, &qe)) return false;
    if (!eval_silent(ctx, c, &v) || (v.type != VT_INT && v.type != VT_REAL) || !eval_silent(ctx, qe, &out->q)) return false;
    if (!score_below(&s, op, v.type == VT_INT ? (double)v.u.i : v.u.r, &out->below)) return false;
    DbError scratch = {0};
    if (out->q.type == VT_TEXT && !vector_of_text(ctx, (Expr *)qe, out->q, &out->q, &scratch)) return false;
    return out->q.type == VT_VECTOR;
}

const Expr *without_caps(EvalCtx *ctx, const Source *src, const Expr *w, int metric, int col, Value q) {
    if (!w) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *l = without_caps(ctx, src, w->a, metric, col, q), *r = without_caps(ctx, src, w->b, metric, col, q);
        if (l == w->a && r == w->b) return w;
        if (!l || !r) return l ? l : r;
        Expr *both = arena_alloc(ctx->arena, sizeof *both);
        *both = *w;
        both->a = (Expr *)l;
        both->b = (Expr *)r;
        return both;
    }
    DistanceCap c;
    const bool same = distance_cap(ctx, src, w, &c) && c.metric == metric && c.col == col && c.q.n == q.n &&
                      memcmp(c.q.u.v, q.u.v, sizeof(float) * q.n) == 0;
    return same ? NULL : w;
}

bool is_not_null(const Expr *w, int col) {
    return w->kind == EX_BINARY && w->op == OP_ISNOT && w->a->kind == EX_COLUMN && w->a->depth == 0 && w->a->col == col &&
           w->b->kind == EX_LITERAL && w->b->lit.type == VT_NULL;
}

const Expr *without_not_null(EvalCtx *ctx, const Expr *w, int col, bool *gone) {
    if (!w) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *l = without_not_null(ctx, w->a, col, gone), *r = without_not_null(ctx, w->b, col, gone);
        if (l == w->a && r == w->b) return w;
        if (!l || !r) return l ? l : r;
        Expr *both = arena_alloc(ctx->arena, sizeof *both);
        *both = *w;
        both->a = (Expr *)l;
        both->b = (Expr *)r;
        return both;
    }
    if (!is_not_null(w, col)) return w;
    *gone = true;
    return NULL;
}

/* The lowest cap in the AND chain w (of distances of one kind). */
static bool find_cap(EvalCtx *ctx, const Source *src, const Expr *w, DistanceCap *c) {
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        DistanceCap d;
        const bool l = find_cap(ctx, src, w->a, c);
        if (!find_cap(ctx, src, w->b, l ? &d : c)) return l;
        if (l && d.metric == c->metric && d.below < c->below) *c = d;
        return true;
    }
    return distance_cap(ctx, src, w, c);
}

/* The distance e, computed by itself. */
static bool distance_itself(EvalCtx *ctx, const Source *src, const Expr *e, DistanceCap *out) {
    const Expr *qe;
    DbError scratch = {0};
    if (!e || !vec_distance_term(e, src, &out->metric, &out->col, &qe) || !eval_silent(ctx, qe, &out->q)) return false;
    if (out->q.type == VT_TEXT && !vector_of_text(ctx, (Expr *)qe, out->q, &out->q, &scratch)) return false;
    return out->q.type == VT_VECTOR;
}

/* Does w put number on that distance? *below: the lowest. */
static bool capped(EvalCtx *ctx, const Source *src, const Expr *w, const DistanceCap *d, double *below) {
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const bool l = capped(ctx, src, w->a, d, below);
        return capped(ctx, src, w->b, d, below) || l;
    }
    DistanceCap c;
    if (!distance_cap(ctx, src, w, &c) || c.metric != d->metric || c.col != d->col || c.q.n != d->q.n || memcmp(c.q.u.v, d->q.u.v, sizeof(float) * d->q.n) != 0) return false;
    if (c.below < *below) *below = c.below;
    return true;
}

bool scan_past_cap(Scan *sc, const Expr *where, const Expr *e) {
    const Source *src = &sc->sl->src[0];
    EvalCtx *ctx = sc->ctx;
    DistanceCap d;
    double below = INFINITY;
    if (!where || !sc->ix || !distance_itself(ctx, src, e, &d) || !capped(ctx, src, where, &d, &below)) return false;
    const Value *row0 = ctx->row;
    const int64_t rowid0 = ctx->rowid;
    bool past = false;
    for (size_t i = 0; i < sc->ix_n && !past; i++) {
        const Row *r = src->t->rows.items[sc->ix[i]];
        Value v;
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        past = eval_silent(ctx, e, &v) && v.type == VT_REAL && v.u.r > below;
    }
    ctx->row = row0;
    ctx->rowid = rowid0;
    return past;
}

/* Of t's rows some[0 .. m) (NULL: all), those that can be under c, in their
 * order; false: not known (an error the usual scan reports). */
static bool rows_below(Db *db, Arena *a, Table *t, const DistanceCap *c, const uint32_t *some, size_t m, uint32_t **out, size_t *n,
                       const char **how) {
    enum { COPY = 16384 }; /* (rows the int8 copy pays for) */
    if (!some) {
        *how = "the index or clusters";
        if (vindex_within(db, t, c->col, c->metric == 1, c->q.u.v, c->q.n, c->below, a, out, n)) return true;
        m = t->rows.len;
    }
    uint32_t *pos = arena_alloc_raw(a, sizeof *pos * (m + 1));
    if (some) memcpy(pos, some, sizeof *pos * m);
    else for (size_t i = 0; i < m; i++) pos[i] = (uint32_t)i;
    VCache *vc = !vector_scan_codes() ? NULL : m >= COPY ? vcache_get(t, c->col, c->metric == 1) : vcache_peek(t, c->col, c->metric == 1);
    size_t o = 0;
    if (vc) {
        *how = "int8 bounds";
        if (vcache_none(vc)) m = vcache_split(vc, pos, m, arena_alloc_raw(a, sizeof *pos * (m + 1)));
        float *lb = arena_alloc_raw(a, sizeof *lb * (m + 1)), *ub = arena_alloc_raw(a, sizeof *ub * (m + 1));
        if (!vcache_bounds(vc, c->q.u.v, c->q.n, pos, m, lb, ub)) return false;
        for (size_t i = 0; i < m; i++) {
            if (lb[i] <= c->below) pos[o++] = pos[i];
        }
    } else {
        *how = "their distances";
        VScored *scored = arena_alloc_raw(a, sizeof *scored * (m + 1));
        bool none; /* (a distance that is NULL is not under the number) */
        if (!vec_distances(t, c->col, c->metric, false, c->q, pos, m, scored, &none)) return false;
        for (size_t i = 0; i < m; i++) {
            if (scored[i].d <= c->below) pos[o++] = scored[i].r;
        }
    }
    *out = pos;
    *n = o;
    return true;
}

enum { FEW = 1024 };

void scan_vec_below(Scan *sc, const Expr *where) {
    const Source *src = &sc->sl->src[0];
    Table *t = src->t;
    EvalCtx *ctx = sc->ctx;
    const size_t n = t->rows.len;
    if (!where || sc->narrowed || sc->ix || t->stream || t->gen || n < FEW || n >= CC_UNDECIDED) return;
    DistanceCap c, top;
    const bool best = distance_itself(ctx, src, sc->topk_e, &top); /* scan_vec_topk finds the best by that one: only a cap on another matters */
    const Expr *caps = best ? without_caps(ctx, src, where, top.metric, top.col, top.q) : where;
    if (!caps || !find_cap(ctx, src, caps, &c)) return;
    /* the other conditions on numbers first, by the columns' copies, if few
     * rows pass them */
    uint32_t *pos = NULL, *found;
    size_t m = 0, o;
    NumTerm nt[8];
    bool all;
    const int nnum = colcache_on() ? colcache_terms(ctx, where, t, nt, 8, false, &all) : 0;
    if (nnum && colcache_worth(t, nt, nnum, 0)) {
        pos = arena_alloc_raw(ctx->arena, sizeof *pos * (n + 1));
        m = colcache_filter(t, nt, nnum, 0, n, false, pos);
        if (m == (size_t)-1 || m > n / 8) pos = NULL;
        for (size_t i = 0; pos && i < m; i++) pos[i] &= ~CC_UNDECIDED;
    }
    const char *how;
    if (!rows_below(ctx->db, ctx->arena, t, &c, pos, m, &found, &o, &how) || (best && o > n / 4)) return;
    sc->ix = found;
    sc->ix_n = o;
    sc->next = 0;
    sc->narrowed = true;
    plan_note(ctx->db, "VECTOR FILTER %s ON %s.%s: %zu of %zu rows left by %s", c.metric ? "vec_distance_l2" : "vec_distance_cosine", src->name,
              t->cols[c.col].name, o, n, how);
}

/* ---- as a join level ---- */

struct NearLevel {
    const Expr *q;  /* of the levels before */
    DistanceCap c;  /* (c.q: this round's) */
    uint32_t *list; /* the last round's rows, cap of them have room */
    size_t cap;
    size_t rounds;
};

/* The condition w (no AND) as a cap on the distance of source k's vectors
 * from one of other sources. */
static bool near_cap(const Scan *sc, int k, const Expr *w, struct NearLevel *nl) {
    if (w->kind != EX_BINARY || w->op < OP_LT || w->op > OP_GE || w->a->konst == w->b->konst) return false;
    const bool turned = w->a->konst;
    const Expr *d = turned ? w->b : w->a, *num = turned ? w->a : w->b;
    const OpKind op = !turned ? w->op : w->op == OP_LT ? OP_GT : w->op == OP_LE ? OP_GE : w->op == OP_GT ? OP_LT : OP_LE;
    Score s;
    Value v;
    if (!score_of(sc->ctx, d, &s) || s.agg || s.in->kind != EX_FUNC || s.in->nargs != 2) return false;
    if (!eval_silent(sc->ctx, num, &v) || (v.type != VT_INT && v.type != VT_REAL)) return false;
    if (!score_below(&s, op, v.type == VT_INT ? (double)v.u.i : v.u.r, &nl->c.below)) return false;
    const Table *t = sc->sl->src[k].t;
    for (int side = 0; side < 2; side++) {
        const int col = access_level_col(sc->sl, k, s.in->args[side]);
        const Expr *q = s.in->args[1 - side];
        if (col < 0 || col >= t->ncols || t->cols[col].vec_dims <= 0 || (access_reads(sc->sl, q) >> k & 1)) continue;
        nl->c.col = col;
        nl->c.metric = strcmp(s.in->fdef->name, "vec_distance_l2") == 0;
        nl->q = q;
        return true;
    }
    return false;
}

static bool near_term(Scan *sc, int k, const Expr *w, struct NearLevel *nl) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return near_term(sc, k, w->a, nl) || near_term(sc, k, w->b, nl);
    return near_cap(sc, k, w, nl) && access_key_ok(sc->sl, sc->lvl, k, nl->q);
}

/* Tables too small, or not in memory, are scanned. */
static bool too_few(const Table *t) { return t->rows.len < FEW || t->rows.len >= CC_UNDECIDED || t->stream || t->gen || t->origin; }

uint32_t near_level_needs(const Scan *sc, int k, const Expr *w) {
    struct NearLevel nl = {0};
    return sc->sl->src[k].t->rows.len >= FEW && near_cap(sc, k, w, &nl) ? access_reads(sc->sl, nl.q) : 0;
}

struct NearLevel *near_level_find(Scan *sc, int k, const Expr *where) {
    const Table *t = sc->sl->src[k].t;
    if (too_few(t)) return NULL;
    struct NearLevel nl = {0};
    bool found = near_term(sc, k, access_cond(sc, where, k, 0), &nl);
    for (int j = 1; j < sc->sl->n && !found; j++) found = near_term(sc, k, access_cond(sc, where, k, j), &nl);
    if (!found) return NULL;
    struct NearLevel *at = arena_alloc(sc->ctx->arena, sizeof *at);
    *at = nl;
    return at;
}

bool near_level_rows(Scan *sc, int k, struct NearLevel *nl, const uint32_t *some, size_t nsome, const uint32_t **list, size_t *n) {
    Table *t = sc->sl->src[k].t;
    EvalCtx *ctx = sc->ctx;
    Arena *a = ctx->arena;
    Value q;
    if (!eval_silent(ctx, nl->q, &q)) return false;
    *n = 0;
    *list = nl->list;
    if (q.type == VT_NULL) return true; /* (no distance is under a number) */
    enum { MANY = 32 }; /* (rounds that each compute all distances cost about as much as clusters) */
    if (!some && ++nl->rounds == MANY && t->rows.len < 1u << 20) {
        if (nl->c.metric == 0) vclusters_make(t, nl->c.col);
        else if (vector_scan_codes()) (void)vcache_get(t, nl->c.col, true);
    }
    const ArenaMark m = arena_mark(a);
    DbError scratch = {0};
    bool ok = q.type == VT_VECTOR || (q.type == VT_TEXT && vector_from_json(a, q.u.s, q.n, &q, &scratch, nl->q->off));
    uint32_t *found, *keep = NULL;
    const char *how;
    size_t o = 0;
    nl->c.q = q;
    ok = ok && (int)q.n == t->cols[nl->c.col].vec_dims && rows_below(ctx->db, a, t, &nl->c, some, nsome, &found, &o, &how);
    if (ok && o) {
        keep = xmalloc(sizeof *keep * o); /* (the search's memory goes, round for round) */
        memcpy(keep, found, sizeof *keep * o);
    }
    arena_release(a, m);
    if (!ok) return false;
    if (o > nl->cap) {
        nl->cap = o + o / 2 + 64;
        nl->list = arena_alloc_raw(a, sizeof *nl->list * nl->cap);
    }
    if (o) memcpy(nl->list, keep, sizeof *keep * o);
    free(keep);
    *list = nl->list;
    *n = o;
    return true;
}

void near_level_note(const Scan *sc, int k, const struct NearLevel *nl, const char *before) {
    const Source *src = &sc->sl->src[k];
    plan_note(sc->ctx->db, "%sSEARCH %s BY %s ON %s (rows within %.6g)", before, src->name, nl->c.metric ? "vec_distance_l2" : "vec_distance_cosine",
              src->t->cols[nl->c.col].name, nl->c.below);
}
