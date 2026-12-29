/* Rows under a distance: WHERE vec_distance_*(col, q) < number (or a score of
 * it over one) without ORDER BY … LIMIT, for one table, and as a join level
 * whose q comes from the rows before it. Found through the index or the
 * clusters of the column (the lists that reach that near), else by the
 * bounds of its int8 copy, else by all distances. The conditions are tested
 * on what is found as ever. */
#include "colcache.h"
#include "colindex_int.h"
#include "functions.h"
#include "pragma.h"
#include "select_int.h"
#include "util.h"
#include "vcache.h"
#include "vecscan.h"
#include "vector.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* w is `vec_distance_*(column, constant) < number` (or <=, or turned
 * round, or of a score: 1 - distance > number) on source src: true for no
 * distance above `below`, and for all below one that passes; or BETWEEN two
 * numbers: true for no distance above `below`. */
typedef struct DistanceCap {
    int metric, col;
    Value q;
    double below;
} DistanceCap;

static bool distance_cap(EvalCtx *ctx, const Source *src, const Expr *w, DistanceCap *out) {
    const bool between = w->kind == EX_BETWEEN && !w->negated && !w->rown;
    if (between ? w->a->konst || !w->b->konst || !w->c->konst : w->kind != EX_BINARY || w->op < OP_LT || w->op > OP_GE || w->a->konst == w->b->konst) return false;
    const bool turned = w->a->konst;
    const Expr *d = turned ? w->b : w->a, *c = turned ? w->a : w->b, *qe;
    OpKind op = !turned ? w->op : w->op == OP_LT ? OP_GT : w->op == OP_LE ? OP_GE : w->op == OP_GT ? OP_LT : OP_LE;
    Value v;
    Score s;
    if (!score_of(ctx, d, &s) || s.agg || !vec_distance_term(s.in, src, &out->metric, &out->col, &qe)) return false;
    if (between) { /* (the one of its two comparisons that is a cap) */
        op = s.down ? OP_GE : OP_LE;
        c = s.down ? w->b : w->c;
    }
    if (!eval_silent(ctx, c, &v) || (v.type != VT_INT && v.type != VT_REAL) || !eval_silent(ctx, qe, &out->q)) return false;
    if (!score_below(&s, op, v.type == VT_INT ? (double)v.u.i : v.u.r, &out->below)) return false;
    DbError scratch = {0};
    if (out->q.type == VT_TEXT && !vector_of_text(ctx, (Expr *)qe, out->q, &out->q, &scratch)) return false;
    return out->q.type == VT_VECTOR;
}

const Expr *cap_term(EvalCtx *ctx, const Source *src, const Expr *where, double *below) {
    if (where->kind == EX_BINARY && where->op == OP_AND) {
        const Expr *e = cap_term(ctx, src, where->a, below);
        return e ? e : cap_term(ctx, src, where->b, below);
    }
    DistanceCap c;
    Score s;
    if (!distance_cap(ctx, src, where, &c) || !score_of(ctx, where->a->konst ? where->b : where->a, &s)) return NULL;
    *below = c.below;
    return s.in;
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
    const bool same = w->kind == EX_BINARY && distance_cap(ctx, src, w, &c) && c.metric == metric && c.col == col && c.q.n == q.n &&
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

bool near_capped(EvalCtx *ctx, const Source *src, const Expr *w) {
    DistanceCap c;
    return w && find_cap(ctx, src, w, &c) && (int)c.q.n == src->t->cols[c.col].vec_dims;
}

bool near_indexed(EvalCtx *ctx, const Source *src, const Expr *w) {
    const Table *t = src->t;
    DistanceCap c;
    const char *how;
    return w && t->rows.len > LARGE_TABLE_ROWS && !t->stream && !t->gen && !t->origin && find_cap(ctx, src, w, &c) &&
           (vindex_find(ctx->db, t, c.col, c.metric == 1, &how, &how) || vclusters_there(t, c.col, c.metric == 1));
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

bool vec_copy_pays(Table *t, int col, size_t m) {
    enum { AT_ONCE = 16384, LEAST = 1024, TIMES = 16 /* searches of all rows: they take as long as the copy */ };
    if (vindex_scan_now(t, col)) return false;
    if (m >= AT_ONCE) return true;
    if (t->rows.len < LEAST) return false;
    return __atomic_add_fetch(&t->cols[col].searched, m, __ATOMIC_RELAXED) > TIMES * (uint64_t)t->rows.len;
}

void vec_searches(Table *t, int col, int metric) {
    enum { MANY = 32 /* searches that each compute all distances cost about as much as clusters */, LEAST = ROWS_FROM(2048), PLACES = 4 };
    static _Thread_local struct {
        const Table *t;
        int col;
        uint32_t n;
        uint64_t statement;
    } seen[PLACES];
    static _Thread_local unsigned last;
    const uint64_t now = colidx_statement();
    if (t->rows.len < LEAST || t->rows.len >= 1u << 20 || t->stream || t->gen || t->origin) return;
    int i = 0;
    while (i < PLACES && !(seen[i].t == t && seen[i].col == col && seen[i].statement == now)) i++;
    if (i == PLACES) {
        i = (int)(last++ % PLACES);
        seen[i].t = t, seen[i].col = col, seen[i].n = 0, seen[i].statement = now;
    }
    if (++seen[i].n != MANY) return;
    if (metric == 0) vclusters_make(t, col);
    else if (vector_scan_codes()) (void)vcache_get(t, col, true);
}

/* The rows that both have (each ascending), into a: how many. */
static size_t in_both(uint32_t *a, size_t n, const uint32_t *b, size_t m) {
    size_t o = 0;
    for (size_t i = 0, j = 0; i < n && j < m; i++) {
        size_t step = 1; /* (b's rows lie close to each other, a's do not) */
        while (j + step < m && b[j + step] <= a[i]) j += step, step *= 2;
        for (; step; step /= 2) {
            if (j + step < m && b[j + step] <= a[i]) j += step;
        }
        if (b[j] == a[i]) a[o++] = a[i];
    }
    return o;
}

static bool ascends(const uint32_t *v, size_t n) {
    bool yes = true;
    for (size_t i = 1; i < n; i++) yes &= v[i - 1] < v[i];
    return yes;
}

/* Of t's rows some[0 .. m) (NULL: all), those that can be under c, in their
 * order; false: not known (an error the usual scan reports). */
static bool rows_below(Db *db, Arena *a, Table *t, const DistanceCap *c, const VcQuery *ready, const uint32_t *some, size_t m, uint32_t **out,
                       size_t *n, const char **how) {
    enum { MANY = ROWS_FROM(4096) };
    if (!some || (m >= MANY && m >= t->rows.len / 4 && ascends(some, m))) { /* (few of a table are looked at one by one) */
        *how = "the index or clusters";
        if (vindex_within(db, t, c->col, c->metric == 1, c->q.u.v, c->q.n, c->below, a, out, n)) {
            if (some) *n = in_both(*out, *n, some, m);
            return true;
        }
    }
    if (!some) m = t->rows.len;
    uint32_t *pos = arena_alloc_raw(a, sizeof *pos * (m + 1));
    if (some) memcpy(pos, some, sizeof *pos * m);
    else for (size_t i = 0; i < m; i++) pos[i] = (uint32_t)i;
    enum { AT_ONCE = 64 /* rows whose distances take less than the query's own codes */ };
    VCache *vc = !vector_scan_codes() || (m < AT_ONCE && !ready) ? NULL : vec_copy_pays(t, c->col, m) ? vcache_get(t, c->col, c->metric == 1) : vcache_peek(t, c->col, c->metric == 1);
    size_t o = 0;
    if (vc) {
        *how = "bounds from the copies";
        if (vcache_none(vc)) m = vcache_split(vc, pos, m, arena_alloc_raw(a, sizeof *pos * (m + 1)));
        if (ready && ready->vc == vc) {
            float *lb = arena_alloc_raw(a, sizeof *lb * (m + 1)), *ub = arena_alloc_raw(a, sizeof *ub * (m + 1));
            vcache_bounds_by(ready, pos, m, lb, ub);
            for (size_t i = 0; i < m; i++) {
                if (lb[i] <= c->below) pos[o++] = pos[i];
            }
        } else {
            uint32_t *near = arena_alloc_raw(a, sizeof *near * (m + 1));
            o = vcache_below(vc, c->q.u.v, c->q.n, pos, m, c->below, near);
            if (o == (size_t)-1) return false;
            pos = near;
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

bool near_some(EvalCtx *ctx, const Source *src, Expr *const *rest, int nrest, uint32_t *rows, size_t *n) {
    Table *t = src->t;
    DistanceCap c;
    int i = 0;
    while (i < nrest && !distance_cap(ctx, src, rest[i], &c)) i++;
    if (i == nrest || t->stream || t->gen || t->origin || t->cols[c.col].vec_dims != (int)c.q.n) return false;
    const ArenaMark m = arena_mark(ctx->arena);
    uint32_t *found;
    const char *how;
    size_t o = 0;
    const bool ok = rows_below(ctx->db, ctx->arena, t, &c, NULL, rows, *n, &found, &o, &how);
    if (ok && o) memcpy(rows, found, sizeof *rows * o);
    if (ok) *n = o;
    arena_release(ctx->arena, m);
    return ok;
}

enum { FEW = 1024 };

int64_t scan_wanted(const Scan *sc) {
    if (sc->first_rows < 0) return sc->enough;
    return sc->order_by < 0 || sc->order_rowid ? sc->first_rows : 0;
}

bool near_found_soon(Scan *sc, const Expr *where, const uint32_t *ix, size_t from, size_t n) {
    enum { TRIED = 256, ENOUGH = 8, ROW_NS = 200 };
    const Table *t = sc->sl->src[0].t;
    const int64_t want = scan_wanted(sc);
    EvalCtx *ctx = sc->ctx;
    const EvalCtx was = *ctx;
    DistanceCap c;
    if (sc->found_soon) return true;
    if (!want || want > TRIED || !find_cap(ctx, &sc->sl->src[0], where, &c)) return false;
    size_t i = 0, passed = 0;
    for (; i < TRIED && i < n && passed < ENOUGH; i++) {
        const Row *r = t->rows.items[ix ? ix[i] : from + i];
        Value v;
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        if (!eval_silent(ctx, where, &v)) break;
        passed += value_truth(v) == 1;
    }
    *ctx = was;
    sc->found_soon = passed && (double)want * (double)i / (double)passed * ROW_NS < (double)n * (8 + t->cols[c.col].vec_dims / 16);
    return sc->found_soon;
}

double near_search_ns(EvalCtx *ctx, const Source *src, const Expr *w, double *found) {
    const Table *t = src->t;
    const double n = (double)t->rows.len;
    DistanceCap c;
    size_t rows, m = 0, near = 0;
    uint32_t *pos;
    if (!near_indexed(ctx, src, w) || !find_cap(ctx, src, w, &c)) return INFINITY;
    const ArenaMark was = arena_mark(ctx->arena);
    const bool lists = vindex_within_look(ctx->db, t, c.col, c.metric == 1, c.q.u.v, c.q.n, c.below, ctx->arena, &rows, &pos, &m);
    if (lists && m) {
        VScored *d = arena_alloc_raw(ctx->arena, sizeof *d * m);
        bool none;
        if (!vec_distances(t, c.col, c.metric, false, c.q, pos, m, d, &none)) m = 0;
        for (size_t i = 0; i < m; i++) near += d[i].d <= c.below;
    }
    arena_release(ctx->arena, was);
    if (!lists) return n * 7 + *found * 200;
    const double close = (double)rows * (m ? ((double)near + 0.5) / (double)m : 1);
    if (close < *found) *found = close;
    return 12000 + (double)rows * (3 + (double)c.q.n / 32) + close * 250;
}

/* The scan reads the n rows pos. */
static void take_near(Scan *sc, const DistanceCap *c, uint32_t *pos, size_t n, const char *how) {
    const Source *src = &sc->sl->src[0];
    sc->ix = pos;
    sc->ix_n = n;
    sc->next = 0;
    sc->narrowed = true;
    plan_note(sc->ctx->db, "VECTOR FILTER %s ON %s.%s: %zu of %zu rows left by %s", c->metric ? "vec_distance_l2" : "vec_distance_cosine", src->name,
              src->t->cols[c->col].name, n, src->t->rows.len, how);
}

bool scan_vec_first(Scan *sc, const Expr *where, size_t listed) {
    const Source *src = &sc->sl->src[0];
    const Table *t = src->t;
    EvalCtx *ctx = sc->ctx;
    DistanceCap c;
    uint32_t *found;
    size_t o;
    if (listed <= clusters_from(t->rows.len) || sc->narrowed || sc->in_order || sc->topk_e || sc->cap_kept || !near_indexed(ctx, src, where) || !find_cap(ctx, src, where, &c)) return false;
    if (scan_wanted(sc) && near_found_soon(sc, where, NULL, 0, t->rows.len)) return false;
    sc->cap_asked = true;
    if (!vindex_within(ctx->db, t, c.col, c.metric == 1, c.q.u.v, c.q.n, c.below, ctx->arena, &found, &o) || o >= listed) return false;
    take_near(sc, &c, found, o, "the index or clusters");
    sc->cap_kept = true;
    return true;
}

void scan_vec_below(Scan *sc, const Expr *where) {
    const Source *src = &sc->sl->src[0];
    Table *t = src->t;
    EvalCtx *ctx = sc->ctx;
    const size_t n = t->rows.len;
    const bool part = sc->narrowed; /* (some rowids: those from sc->next to sc->end) */
    if (!where || sc->cap_kept || t->stream || t->gen || n < FEW || n >= CC_UNDECIDED || (part && (sc->ix ? sc->ix_n : sc->end - sc->next) < FEW)) return;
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
    const int nnum = colcache_on() ? colcache_terms(ctx, where, t, n, nt, 8, &all) : 0;
    if (nnum && !part && colcache_worth(t, nt, nnum, 0)) {
        pos = arena_alloc_raw(ctx->arena, sizeof *pos * (n + 1));
        m = colcache_filter(t, nt, nnum, 0, n, false, pos);
        if (m == (size_t)-1 || m > n / 8) pos = NULL;
        for (size_t i = 0; pos && i < m; i++) pos[i] &= ~CC_UNDECIDED;
    }
    const char *how;
    if (sc->ix && ((sc->first_rows >= 0 && !scan_wanted(sc)) || (sc->may_stop && !scan_wanted(sc)))) return;
    if ((sc->ix || pos || !(vindex_find(ctx->db, t, c.col, c.metric == 1, &how, &how) || vclusters_there(t, c.col, c.metric == 1))) &&
        near_found_soon(sc, where, sc->ix ? sc->ix : pos, part ? sc->next : 0, sc->ix ? sc->ix_n : pos ? m : part ? sc->end - sc->next : n)) return;
    if (!pos && !sc->ix) vec_searches(t, c.col, c.metric);
    const size_t some = sc->ix ? sc->ix_n : m; /* (few of them are looked at one by one) */
    if ((pos || (sc->ix && !sc->in_order && n > LARGE_TABLE_ROWS)) && some > clusters_from(n) && !sc->cap_asked &&
        vindex_within(ctx->db, t, c.col, c.metric == 1, c.q.u.v, c.q.n, c.below, ctx->arena, &found, &o) && o < some) {
        how = "the index or clusters";
        if (sc->ix) sc->ix_key = NULL, sc->ix_neq = 0, sc->xp = NULL; /* (the table's order) */
    } else if (!rows_below(ctx->db, ctx->arena, t, &c, NULL, sc->ix ? sc->ix : pos, sc->ix ? sc->ix_n : m, &found, &o, &how) || (best && o > n / 4)) {
        return;
    }
    if (part && !sc->ix) { /* (they are in the table's order) */
        size_t from = 0;
        while (from < o && found[from] < sc->next) from++;
        while (o > from && found[o - 1] >= sc->end) o--;
        found += from;
        o -= from;
    }
    take_near(sc, &c, found, o, how);
}

/* ---- as a join level ---- */

struct NearLevel {
    const Expr *q;  /* of the levels before */
    DistanceCap c;  /* (c.q: this round's) */
    uint32_t *list; /* the last round's rows, cap of them have room */
    size_t cap;
    VcQuery ready;  /* for bounds: c.q as it was `asked`, if that is one vector for many rounds */
    Value asked;
    int changed;
    const struct NearPairs *pairs; /* the cap is, or may be lower than c.below: that of the best pairs so far (NULL: not) */
};

/* ORDER BY a distance between two tables LIMIT k: what is found already
 * tells how near the others have to be. */
struct NearPairs {
    Score score;
    bool desc;
    const Collector *c;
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

/* No distance from a vector of the column can be NULL (and come first): none
 * is itself or, by the cosine, has no direction. */
static bool all_there(const Table *t, int col, bool cosine) {
    for (size_t i = 0; i < t->rows.len; i++) {
        const Value *v = &t->rows.items[i]->vals[col];
        if (v->type != VT_VECTOR) return false;
        uint32_t x = 0;
        while (cosine && x < v->n && !(fabsf(v->u.v[x]) > 1e-15f)) x++;
        if (cosine && x == v->n) return false;
    }
    return true;
}

void scan_near_pairs(Scan *sc, const Expr *e, const OrderTerm *by, const Collector *c) {
    Score s;
    if (sc->ctx->sel && sc->ctx->sel->capped) return;
    if (!c->k || !score_of(sc->ctx, e, &s) || s.agg || s.down != by->desc || s.in->kind != EX_FUNC || s.in->nargs != 2) return;
    int of[2], cols[2];
    for (int i = 0; i < 2; i++) {
        const Expr *v = s.in->args[i];
        const int k = v->kind == EX_COLUMN && !v->depth && v->col >= 0 ? access_src_of_col(sc->sl, v->col) : -1;
        const int col = k < 0 ? -1 : access_level_col(sc->sl, k, v);
        const Table *t = k < 0 ? NULL : sc->sl->src[k].t;
        if (!t || col < 0 || col >= t->ncols || t->cols[col].vec_dims <= 0 || t->stream || t->gen || t->origin) return;
        of[i] = k;
        cols[i] = col;
    }
    if (of[0] == of[1]) return;
    for (int i = 0; i < 2 && (by->nulls ? by->nulls == 1 : !by->desc); i++) { /* (a pass over the tables: last) */
        if (!all_there(sc->sl->src[of[i]].t, cols[i], strcmp(s.in->fdef->name, "vec_distance_cosine") == 0)) return;
    }
    struct NearPairs *p = arena_alloc(sc->ctx->arena, sizeof *p);
    *p = (struct NearPairs){.score = s, .desc = by->desc, .c = c};
    sc->pairs = p;
}

/* The distance that ORDER BY goes by, as one of source k's vectors from those
 * of the levels before. */
static bool near_pair(const Scan *sc, int k, struct NearLevel *nl) {
    const struct NearPairs *p = sc->pairs;
    if (!p || sc->rj) return false;
    for (int i = 0; i < sc->sl->n; i++) {
        if (sc->fills[i]) return false; /* (a row of NULLs, whose distance is one, comes where none is found) */
    }
    for (int side = 0; side < 2; side++) {
        const int col = access_level_col(sc->sl, k, p->score.in->args[side]);
        const Expr *q = p->score.in->args[1 - side];
        if (col < 0 || !access_key_ok(sc->sl, sc->lvl, k, q)) continue;
        const int metric = strcmp(p->score.in->fdef->name, "vec_distance_l2") == 0;
        if (nl->q && (nl->c.col != col || nl->c.metric != metric || nl->q->kind != EX_COLUMN || nl->q->col != q->col)) return false;
        if (!nl->q) nl->c.below = INFINITY;
        nl->c.col = col;
        nl->c.metric = metric;
        nl->q = q;
        nl->pairs = p;
        return true;
    }
    return false;
}

/* The cap now; INFINITY: none yet. */
static double cap_now(const Scan *sc, const struct NearLevel *nl) {
    const Value *worst = nl->pairs && nl->pairs == sc->pairs ? collector_worst(nl->pairs->c) : NULL;
    double below;
    if (!worst || (worst->type != VT_INT && worst->type != VT_REAL)) return nl->c.below;
    if (!score_below(&nl->pairs->score, nl->pairs->desc ? OP_GE : OP_LE, worst->type == VT_INT ? (double)worst->u.i : worst->u.r, &below)) return nl->c.below;
    return below < nl->c.below ? below : nl->c.below;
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
    if (!found) nl = (struct NearLevel){0};
    found = near_pair(sc, k, &nl) || found;
    if (!found) return NULL;
    struct NearLevel *at = arena_alloc(sc->ctx->arena, sizeof *at);
    *at = nl;
    return at;
}

/* q made ready for the bounds, which takes as long as those of some 20 rows:
 * a level that is asked for the few rows of a key has the same q again and
 * again. NULL: not so. */
static const VcQuery *ready_query(struct NearLevel *nl, Table *t, Value q, Arena *a) {
    enum { CHANGES = 4 };
    const VCache *vc = q.type == VT_VECTOR && nl->changed < CHANGES && vector_scan_codes() ? vcache_peek(t, nl->c.col, nl->c.metric == 1) : NULL;
    if (!vc) return NULL;
    if (nl->ready.vc == vc && nl->asked.n == q.n && memcmp(nl->asked.u.v, q.u.v, sizeof(float) * q.n) == 0) return &nl->ready;
    nl->changed++;
    nl->ready.vc = NULL;
    float *v = arena_alloc_raw(a, sizeof *v * (q.n + 1));
    nl->asked = q;
    nl->asked.u.v = memcpy(v, q.u.v, sizeof *v * q.n);
    return vcache_query_in(vc, q.u.v, q.n, a, &nl->ready) ? &nl->ready : NULL;
}

bool near_level_rows(Scan *sc, int k, struct NearLevel *nl, const uint32_t *some, size_t nsome, const uint32_t **list, size_t *n) {
    Table *t = sc->sl->src[k].t;
    EvalCtx *ctx = sc->ctx;
    Arena *a = ctx->arena;
    Value q;
    DistanceCap cap = nl->c;
    cap.below = cap_now(sc, nl);
    if (cap.below == INFINITY || !eval_silent(ctx, nl->q, &q)) return false;
    *n = 0;
    *list = nl->list;
    if (q.type == VT_NULL) return true; /* (no distance is under a number) */
    if (!some) vec_searches(t, cap.col, cap.metric);
    const VcQuery *ready = some ? ready_query(nl, t, q, a) : NULL;
    const ArenaMark m = arena_mark(a);
    DbError scratch = {0};
    bool ok = q.type == VT_VECTOR || (q.type == VT_TEXT && vector_from_json(a, q.u.s, q.n, &q, &scratch, nl->q->off));
    uint32_t *found, *keep = NULL;
    const char *how;
    size_t o = 0;
    cap.q = q;
    ok = ok && (int)q.n == t->cols[cap.col].vec_dims && rows_below(ctx->db, a, t, &cap, ready, some, nsome, &found, &o, &how);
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
    char within[64] = "nearer than the best pairs so far";
    if (nl->c.below < INFINITY) snprintf(within, sizeof within, "within %.6g", nl->c.below);
    plan_note(sc->ctx->db, "%sSEARCH %s BY %s ON %s (rows %s)", before, src->name, nl->c.metric ? "vec_distance_l2" : "vec_distance_cosine",
              src->t->cols[nl->c.col].name, within);
}
