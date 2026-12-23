/* Vector top-k pushdown (see exec_int.h scan_vec_topk): for
 *   SELECT … FROM t [WHERE …] ORDER BY vec_distance_*(col, q) [, …] LIMIT k
 * the distances of the candidate rows are computed in one tight loop (the
 * same distance functions as the SQL calls, so the values are bit-equal),
 * and the scan then visits only the rows that can be among the first k,
 * plus every row tied with the k-th, in the scan's own order (ties are
 * broken by arrival). The executor re-evaluates WHERE and
 * ORDER BY for those rows and sorts them as usual, so the answer is the
 * one a full scan gives. Anything unusual (a NULL, non-vector or
 * wrong-sized value in col, an error in WHERE or in q) leaves the scan as
 * it was: the normal path then reports errors and orders NULLs. */
#include "distance.h"
#include "exec_int.h"
#include "functions.h"
#include "colcache.h"
#include "ivf.h"
#include "methods.h"
#include "pragma.h"
#include "threads.h"
#include "vcache.h"
#include "vector.h"

#include <math.h>
#include <string.h>
#include <unistd.h>

typedef struct VScored {
    double d;
    uint32_t r;
} VScored;

/* Max-heap of the k smallest keys: h[0] is the k-th smallest. */
static void vheap_down(double *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        if (l < n && h[l] > h[m]) m = l;
        if (l + 1 < n && h[l + 1] > h[m]) m = l + 1;
        if (m == i) return;
        double t = h[i];
        h[i] = h[m];
        h[m] = t;
        i = m;
    }
}

static void fheap_down(float *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        if (l < n && h[l] > h[m]) m = l;
        if (l + 1 < n && h[l + 1] > h[m]) m = l + 1;
        if (m == i) return;
        float t = h[i];
        h[i] = h[m];
        h[m] = t;
        i = m;
    }
}

/* Evaluates e without reporting an error (false then). */
static bool eval_silent(EvalCtx *ctx, const Expr *e, Value *v) {
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, e, v);
    ctx->err = saved;
    return ok;
}

/* WHERE as an AND chain of `col op number` (op one of = != < <= > >=, the
 * column of this table without TEXT affinity, the number a constant):
 * tested per row on the stored value when it is a number (no comparison
 * converts it then), else the whole WHERE is evaluated for that row. */
static bool num_terms(EvalCtx *ctx, const Expr *w, const Table *t, NumTerm *out, int *n, int max) {
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        return num_terms(ctx, w->a, t, out, n, max) && num_terms(ctx, w->b, t, out, n, max);
    }
    if (w->kind != EX_BINARY || *n >= max) return false;
    OpKind op = w->op;
    if (op != OP_EQ && op != OP_NE && op != OP_LT && op != OP_LE && op != OP_GT && op != OP_GE) return false;
    const Expr *c = w->a, *k = w->b;
    if (c->kind != EX_COLUMN) { /* constant op column: flip */
        c = w->b;
        k = w->a;
        op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : op == OP_GE ? OP_LE : op;
    }
    if (c->kind != EX_COLUMN || c->depth != 0 || c->col < 0 || c->col >= t->ncols || !expr_fixed(k)) return false;
    if (col_cmp_aff(t, c->col) == AFF_TEXT) return false;
    Value v;
    if (!eval_silent(ctx, k, &v) || (v.type != VT_INT && v.type != VT_REAL)) return false;
    out[(*n)++] = (NumTerm){.col = c->col, .op = op, .k = v};
    return true;
}

/* 1 kept, 0 not, -1 a stored value is not a number (evaluate WHERE). */
static int num_test(const NumTerm *nt, int n, const Value *vals) {
    for (int i = 0; i < n; i++) {
        Value v = vals[nt[i].col];
        if (v.type == VT_NULL) return 0;
        if (v.type != VT_INT && v.type != VT_REAL) return -1;
        int c = value_compare(v, nt[i].k);
        bool ok;
        switch (nt[i].op) {
        case OP_EQ: ok = c == 0; break;
        case OP_NE: ok = c != 0; break;
        case OP_LT: ok = c < 0; break;
        case OP_LE: ok = c <= 0; break;
        case OP_GT: ok = c > 0; break;
        default: ok = c >= 0; break;
        }
        if (!ok) return 0;
    }
    return 1;
}

bool vec_distance_term(const Expr *e, const Source *src, int *metric, int *col, const Expr **q) {
    if (e->kind != EX_FUNC || e->nargs != 2 || e->win || !e->fdef) return false;
    if (strcmp(e->fdef->name, "vec_distance_cosine") == 0) *metric = 0;
    else if (strcmp(e->fdef->name, "vec_distance_l2") == 0) *metric = 1;
    else return false;
    for (int side = 0; side < 2; side++) {
        const Expr *c = e->args[side], *k = e->args[1 - side];
        if (c->kind != EX_COLUMN || c->depth != 0 || c->col < 0 || c->col >= src->t->ncols || !k->konst) continue;
        *col = c->col;
        *q = k;
        return true;
    }
    return false;
}

typedef struct DistJob {
    const Table *t;
    int col, metric;
    bool desc, ok, none;
    Value q;
    const uint32_t *pos;
    VScored *out;
    size_t lo, hi;
} DistJob;

static void *dist_run(void *arg) {
    DistJob *j = arg;
    const Value q = j->q;
    Row *const *rows = j->t->rows.items;
    /* Rows are separate blocks: their headers are fetched PF_ROW rows
     * ahead and their vectors PF_VEC rows ahead (the header is cached by
     * then), so the loop does not wait on memory per row. */
    enum { PF_ROW = 32, PF_VEC = 8 };
    for (size_t i = j->lo; i < j->hi; i++) {
        if (i + PF_ROW < j->hi) __builtin_prefetch(rows[j->pos[i + PF_ROW]]);
        if (i + PF_VEC < j->hi) {
            Value pv = rows[j->pos[i + PF_VEC]]->vals[j->col];
            if (pv.type == VT_VECTOR) {
                const char *p = (const char *)pv.u.v;
                for (size_t off = 0; off < (size_t)pv.n * sizeof(float); off += 64) __builtin_prefetch(p + off);
            }
        }
        Value v = rows[j->pos[i]]->vals[j->col];
        double d = 0;
        bool none = v.type == VT_NULL;
        if (!none && (v.type != VT_VECTOR || v.n != q.n)) {
            j->ok = false; /* the normal path reports it */
            return NULL;
        }
        if (j->metric == 1) {
            if (!none) d = distance_l2(v.u.v, q.u.v, q.n);
        } else if (!none) {
            none = !distance_cosine(v.u.v, q.u.v, q.n, &d);
        }
        if (isnan(d)) {
            j->ok = false;
            return NULL;
        }
        j->none = j->none || none;
        j->out[i] = (VScored){none ? NAN : j->desc ? -d : d, j->pos[i]};
    }
    return NULL;
}

/* out[i] = distance of row pos[i] (negated for DESC; NAN: it is NULL, then
 * *none); false if a vector cannot be compared. Large inputs are split over
 * threads. */
static bool distances(const Table *t, int col, int metric, bool desc, Value q, const uint32_t *pos, size_t m,
                      VScored *out, bool *none) {
    enum { MIN_PER_THREAD = 16384 };
    int nt = threads_max();
    if ((size_t)nt > m / MIN_PER_THREAD) nt = (int)(m / MIN_PER_THREAD);
    if (nt < 1) nt = 1;
    (void)distance_method(); /* resolved before the threads read it */
    DistJob one, *jobs = nt == 1 ? &one : xmalloc(sizeof *jobs * (size_t)nt);
    for (int k = 0; k < nt; k++) {
        jobs[k] = (DistJob){t, col, metric, desc, true, false, q, pos, out, m * (size_t)k / (size_t)nt,
                            m * (size_t)(k + 1) / (size_t)nt};
    }
    threads_run(jobs, sizeof *jobs, nt, dist_run);
    bool ok = true;
    *none = false;
    for (int k = 0; k < nt; k++) {
        ok = ok && jobs[k].ok;
        *none = *none || jobs[k].none;
    }
    if (jobs != &one) free(jobs);
    return ok;
}

/* WHERE for one candidate row of an index search. */
typedef struct KeepCtx {
    EvalCtx *ctx;
    const Table *t;
    const Expr *where;
    size_t asked; /* calls */
} KeepCtx;

static bool keep_row(void *ud, uint32_t pos, bool *err) {
    KeepCtx *kc = ud;
    kc->asked++;
    const Row *row = kc->t->rows.items[pos];
    kc->ctx->row = row->vals;
    kc->ctx->rowid = row->rowid;
    Value w;
    if (!eval_silent(kc->ctx, kc->where, &w)) {
        *err = true;
        return false;
    }
    return value_truth(w) == 1;
}

/* The share kept / n measured on a sample, with a standard deviation on
 * top. */
static double more_than(size_t kept, size_t n) {
    double p = (double)kept / (double)n, s = p + sqrt(p * (1 - p) / (double)n);
    return s < 1 ? s : 1;
}

/* What a search through the index knows about WHERE. */
typedef struct IndexFilter {
    NumTerm nt[8];         /* the terms WHERE begins with that method ivf_est can test on column copies */
    int n;
    bool all;              /* they are the whole of it */
    ColTests room;
    const ColTests *tests; /* the copies, or NULL: every row is asked */
    double share;          /* of the rows kept, about, rather more than less */
    size_t asked;          /* rows asked so far */
} IndexFilter;

static void filter_copies(Table *t, IndexFilter *f) {
    if (!f->n || !colcache_tests(t, f->nt, f->n, &f->room)) return;
    f->room.all = f->all;
    f->tests = &f->room;
}

/* The share of WHERE measured on the copies (cheap: many rows; the search
 * itself weighs what is better); false: so few rows are left that all
 * their distances are quickly computed. */
static bool many_kept(EvalCtx *ctx, const Table *t, IndexFilter *f) {
    enum { MANY = 2048 };
    size_t n = t->rows.len;
    uint32_t *pos = arena_alloc_raw(ctx->arena, sizeof(uint32_t) * MANY * 2);
    for (size_t i = 0; i < MANY; i++) { /* spread over the table, but not evenly: values often repeat with a step */
        size_t from = i * n / MANY, to = (i + 1) * n / MANY;
        pos[i] = (uint32_t)(from + (i * 2654435761u >> 7) % (to > from ? to - from : 1));
    }
    size_t kept = colcache_pass(f->tests, pos, MANY, pos + MANY);
    f->share = more_than(kept, MANY);
    return kept * n >= (size_t)MANY * 500;
}

/* With a filter, an index search tests about 1/share times as many rows to
 * find k that pass; where they are asked one by one, the filter-first scan
 * below is faster from below ~5% kept (estimated on 128 rows spread over
 * the table; 1M x 384, clustered: 10% kept 1.77 -> 0.68 ms through the
 * index, 1% about even, 0.1% slower; tools/vec_recall.py, 2026-12-21).
 * With the copies of the filter's columns it is slower only for a few
 * tenths of a percent. */
static bool index_pays(EvalCtx *ctx, Table *t, int col, int metric, const Expr *where, IndexFilter *f) {
    *f = (IndexFilter){.share = 1};
    if (!where) return true;
    const char *name, *method;
    if (colcache_on() && vindex_find(ctx->db, t, col, metric == 1, &name, &method) &&
        (vector_recall() < 1 ? strcmp(method, "ivf_est") == 0 || strcmp(method, "ivf_rank") == 0
                             : strncmp(method, "ivf", 3) == 0)) {
        f->n = colcache_terms(ctx, where, t, f->nt, 8, false, &f->all);
        if (f->n && colcache_worth(t, f->nt, f->n, 0)) filter_copies(t, f);
    }
    if (f->tests && f->all) return many_kept(ctx, t, f);
    enum { SAMPLE = 128 };
    size_t n = t->rows.len, kept = 0;
    const Value *row0 = ctx->row;
    int64_t rowid0 = ctx->rowid;
    KeepCtx kc = {ctx, t, where, 0};
    bool ok = true;
    for (size_t i = 0; i < SAMPLE && ok; i++) {
        bool err = false;
        kept += keep_row(&kc, (uint32_t)(i * n / SAMPLE), &err);
        ok = !err;
    }
    ctx->row = row0;
    ctx->rowid = rowid0;
    f->share = more_than(kept, SAMPLE);
    f->asked = SAMPLE;
    if (!ok) return false;
    if (kept * 20 >= SAMPLE) return true; /* ≥ 5% */
    if (f->n && f->all) { /* the scan needs the copies as well */
        filter_copies(t, f);
        return f->tests && many_kept(ctx, t, f);
    }
    return false;
}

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
    if (out->q.type == VT_TEXT && !vector_from_json(ctx->arena, out->q.u.s, out->q.n, &out->q, &scratch, qe->off)) return false;
    return out->q.type == VT_VECTOR;
}

/* w without its AND terms that cap this very distance (w itself if there
 * are none, NULL if nothing else is left). */
static const Expr *without_caps(EvalCtx *ctx, const Source *src, const Expr *w, int metric, int col, Value q) {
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

static bool not_null(const Expr *w, int col) {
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
    if (!not_null(w, col)) return w;
    *gone = true;
    return NULL;
}

static const Expr *find_cap(EvalCtx *ctx, const Source *src, const Expr *w, DistanceCap *c) {
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = find_cap(ctx, src, w->a, c);
        return e ? e : find_cap(ctx, src, w->b, c);
    }
    return distance_cap(ctx, src, w, c) ? w : NULL;
}

/* WHERE vec_distance_*(col, q) < number without ORDER BY that distance
 * LIMIT k: the rows it can keep, from the int8 copy's bounds or the exact
 * distances, on all cores. WHERE is tested on each of them as ever. */
void scan_vec_below(Scan *sc, const Expr *where) {
    const Source *src = &sc->sl->src[0];
    Table *t = src->t;
    EvalCtx *ctx = sc->ctx;
    const size_t n = t->rows.len;
    enum { FEW = 1024, COPY = 16384 }; /* (rows the copy pays for, as below) */
    if (!where || sc->narrowed || sc->ix || t->stream || t->gen || n < FEW || n >= CC_UNDECIDED) return;
    int metric, col;
    const Expr *qe;
    if (sc->topk_e && vec_distance_term(sc->topk_e, src, &metric, &col, &qe)) return; /* scan_vec_topk's */
    DistanceCap c;
    if (!find_cap(ctx, src, where, &c)) return;
    uint32_t *pos = arena_alloc_raw(ctx->arena, sizeof *pos * (n + 1));
    size_t m = 0;
    NumTerm nt[8];
    bool all;
    const int nnum = colcache_on() ? colcache_terms(ctx, where, t, nt, 8, false, &all) : 0;
    const size_t cm = nnum && colcache_worth(t, nt, nnum, 0) ? colcache_filter(t, nt, nnum, 0, n, false, pos) : (size_t)-1;
    if (cm != (size_t)-1) {
        for (size_t i = 0; i < cm; i++) pos[i] &= ~CC_UNDECIDED;
        m = cm;
    } else {
        for (; m < n; m++) pos[m] = (uint32_t)m;
    }
    VCache *vc = !vector_scan_codes() ? NULL : m >= COPY ? vcache_get(t, c.col, c.metric == 1) : vcache_peek(t, c.col, c.metric == 1);
    size_t o = 0;
    if (vc) {
        if (vcache_none(vc)) m = vcache_split(vc, pos, m, arena_alloc_raw(ctx->arena, sizeof *pos * (m + 1)));
        float *lb = arena_alloc_raw(ctx->arena, sizeof *lb * (m + 1)), *ub = arena_alloc_raw(ctx->arena, sizeof *ub * (m + 1));
        if (!vcache_bounds(vc, c.q.u.v, c.q.n, pos, m, lb, ub)) return;
        for (size_t i = 0; i < m; i++) {
            if (lb[i] <= c.below) pos[o++] = pos[i];
        }
    } else {
        for (size_t i = 0; i < m; i++) {
            if (t->rows.items[pos[i]]->vals[c.col].type != VT_NULL) pos[o++] = pos[i];
        }
        m = o;
        VScored *scored = arena_alloc_raw(ctx->arena, sizeof *scored * (m + 1));
        bool none; /* (a distance that is NULL is not under the number) */
        if (!distances(t, c.col, c.metric, false, c.q, pos, m, scored, &none)) return; /* (the usual scan reports it) */
        o = 0;
        for (size_t i = 0; i < m; i++) {
            if (scored[i].d <= c.below) pos[o++] = scored[i].r;
        }
    }
    sc->ix = pos;
    sc->ix_n = o;
    sc->next = 0;
    sc->narrowed = true;
    plan_note(ctx->db, "VECTOR FILTER %s ON %s.%s: %zu of %zu rows left by %s", c.metric ? "vec_distance_l2" : "vec_distance_cosine", src->name,
              t->cols[c.col].name, o, n, vc ? "int8 bounds" : "their distances");
}

/* Rows a (found) and b, without a common one, into one array, in the order
 * of the scan. */
static uint32_t *join_rows(const Scan *sc, Arena *a, const uint32_t *x, size_t nx, const uint32_t *y, size_t ny) {
    uint32_t *o = arena_alloc_raw(a, sizeof *o * (nx + ny + 1));
    size_t i = 0, j = 0, n = 0;
    if (!sc->ix) { /* ascending, all of them */
        while (i < nx || j < ny) o[n++] = j == ny || (i < nx && x[i] < y[j]) ? x[i++] : y[j++];
        return o;
    }
    for (size_t k = 0; k < sc->ix_n && n < nx + ny; k++) { /* (both are in its order) */
        if (i < nx && x[i] == sc->ix[k]) o[n++] = x[i++];
        else if (j < ny && y[j] == sc->ix[k]) o[n++] = y[j++];
    }
    return o;
}

/* Of the rows without a distance, those WHERE keeps. */
static size_t nones_kept(EvalCtx *ctx, const Table *t, const Expr *where, uint32_t *pos, size_t n) {
    const Value *row0 = ctx->row;
    const int64_t rowid0 = ctx->rowid;
    size_t o = 0;
    for (size_t i = 0; i < n; i++) {
        const Row *r = t->rows.items[pos[i]];
        Value w;
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        if (!where || !eval_silent(ctx, where, &w) || value_truth(w) == 1) pos[o++] = pos[i]; /* (an error: the scan reports it) */
    }
    ctx->row = row0;
    ctx->rowid = rowid0;
    return o;
}

static bool vec_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k) {
    const SourceList *sl = sc->sl;
    if (sl->n != 1 || sc->done || s->distinct || s->norder < 1 || k < 0) return true;
    const Source *src = &sl->src[0];
    const Table *t = src->t;
    if (t->stream) return true;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    int metric, col;
    const Expr *qe;
    if (!vec_distance_term(e, src, &metric, &col, &qe)) return true;
    size_t n = sc->ix ? sc->ix_n : sc->narrowed ? sc->end - sc->next : t->rows.len;
    size_t first = sc->ix ? 0 : sc->next;
    if (n <= (size_t)k || n < 64) return true; /* nothing to skip */
    EvalCtx *ctx = sc->ctx;
    Value q;
    if (!eval_silent(ctx, qe, &q)) return true;
    if (q.type == VT_TEXT) {
        DbError scratch = {0};
        if (!vector_from_json(ctx->arena, q.u.s, q.n, &q, &scratch, qe->off)) return true;
    }
    if (q.type != VT_VECTOR) return true;
    bool desc = s->order[0].desc;
    /* `distance < number` on the same distance: the nearest k of the others,
     * then those under it (WHERE is tested on what this scan leaves) */
    bool has = false; /* WHERE col IS NOT NULL */
    const Expr *w1 = without_not_null(ctx, s->where, col, &has);
    const Expr *where = desc ? w1 : without_caps(ctx, src, w1, metric, col, q);
    const bool capped = where != w1;
    /* rows whose distance is NULL come before all others, or after them */
    const bool last = s->order[0].nulls ? s->order[0].nulls == 2 : desc;
    VecNone none = {.want = last || capped ? NONE_NOT : has ? NONE_ZERO : NONE_ALL};
    /* through a vector index of this column and metric (exact candidates,
     * vindex_topk), unless WHERE already narrowed the scan */
    const char *why = NULL; /* why the vector index (if any) is not used */
    IndexFilter f;
    const char *found, *how_found;
    const bool indexed = vindex_find(ctx->db, t, col, metric == 1, &found, &how_found);
    const bool lists = indexed || vclusters_there(t, col, metric == 1);
    if (lists && !sc->ix && !sc->narrowed && !desc && (size_t)k < n && index_pays(ctx, src->t, col, metric, where, &f)) {
        /* an exact search (target 1) tests the filter's terms on the column
         * copies too, before each member's int8 bound (made here only once
         * the index was chosen, so the choice stays as it was) */
        if (where && !f.tests && colcache_on() && vector_recall() >= 1 && indexed && strncmp(how_found, "ivf", 3) == 0) {
            f.n = colcache_terms(ctx, where, src->t, f.nt, 8, false, &f.all);
            if (f.n && colcache_worth(src->t, f.nt, f.n, 0)) filter_copies(src->t, &f);
        }
        KeepCtx kc = {ctx, t, where, f.asked};
        uint32_t *ipos;
        size_t in;
        const char *iname = NULL, *imethod = "ivf";
        IvfStats st;
        const Value *row0 = ctx->row;
        int64_t rowid0 = ctx->rowid;
        bool hit = vindex_topk(ctx->db, t, col, metric == 1, q.u.v, q.n, (size_t)k, where ? keep_row : NULL, &kc,
                               f.share, f.tests, ctx->arena, &ipos, &in, &none, &iname, &imethod, &st);
        if (hit && last && st.none && in < (size_t)k) hit = false; /* (some of those are needed) */
        if (hit && none.n) {
            none.n = nones_kept(ctx, t, where, none.pos, none.n);
            sc->topk_nones = none.n > 0;
            if (none.n >= (size_t)k) in = 0;
            ipos = join_rows(sc, ctx->arena, ipos, in, none.pos, none.n);
            in += none.n;
        }
        ctx->row = row0;
        ctx->rowid = rowid0;
        if (f.n && !f.tests) colcache_worth(src->t, f.nt, f.n, kc.asked);
        if (hit) {
            sc->ix = ipos;
            sc->ix_n = in;
            sc->next = 0;
            sc->narrowed = true;
            char rb[32], how[120];
            if (!iname) {
                plan_note(ctx->db,
                          "VECTOR TOP %lld BY %s ON %s.%s: exact search in clusters made while loading, no vector index: "
                          "%zu of %zu lists, %zu rows",
                          (long long)k, metric ? "vec_distance_l2" : "vec_distance_cosine", src->name, t->cols[col].name,
                          st.lists_scanned, st.lists, st.rows_tested);
                return true;
            }
            if (st.miss > 0) {
                snprintf(how, sizeof how, "approximate search: at most %.3g of the %lld nearest expected in the lists left out",
                         st.miss, (long long)k);
            } else if (st.nprobe > 0) {
                snprintf(how, sizeof how, "approximate search: nprobe %d (from the build's recall curve)", st.nprobe);
            } else {
                snprintf(how, sizeof how, "exact search");
            }
            plan_note(ctx->db,
                      "VECTOR TOP %lld BY %s ON %s.%s USING VECTOR INDEX %s (method %s, recall target %s; %s: %zu of "
                      "%zu lists, %zu rows)",
                      (long long)k, metric ? "vec_distance_l2" : "vec_distance_cosine", src->name, t->cols[col].name,
                      iname, imethod, vector_recall_text(rb, sizeof rb), how, st.lists_scanned, st.lists,
                      st.rows_tested);
            return true;
        }
        why = "the index cannot bound this query well (it is far from every list): a scan is faster";
    } else {
        why = sc->ix || sc->narrowed ? "WHERE already narrowed the rows"
              : desc               ? "descending distances"
                                   : "the filter keeps under 5% of the rows: filtering first is faster";
    }
    /* 1: the rows WHERE keeps (main thread: the evaluator is not
     * thread-safe) */
    uint32_t *pos = arena_alloc_raw(ctx->arena, sizeof *pos * (n + 1));
    size_t m = 0;
    const Value *saved_row = ctx->row;
    int64_t saved_rowid = ctx->rowid;
    bool usable = true;
    NumTerm nt[8];
    int nnum = 0;
    if (where && !num_terms(ctx, where, t, nt, &nnum, 8)) nnum = 0;
    /* filter_scan columns: the terms read contiguous column copies; only
     * rows with a value that is not a number get WHERE in full */
    size_t cm = nnum && !sc->ix && colcache_on() ? colcache_filter(src->t, nt, nnum, first, first + n, false, pos) : (size_t)-1;
    if (cm != (size_t)-1) {
        for (size_t x = 0; x < cm && usable; x++) {
            uint32_t p = pos[x];
            if (!(p & CC_UNDECIDED)) {
                pos[m++] = p;
                continue;
            }
            const Row *row = t->rows.items[p & ~CC_UNDECIDED];
            ctx->row = row->vals;
            ctx->rowid = row->rowid;
            Value w;
            if (!eval_silent(ctx, where, &w)) usable = false;
            else if (value_truth(w) == 1) pos[m++] = p & ~CC_UNDECIDED;
        }
        n = 0; /* (done: skip the row loop) */
    }
    if (!where) { /* every row: a plain copy of the positions */
        if (sc->ix) memcpy(pos, sc->ix, sizeof *pos * n);
        else for (size_t i = 0; i < n; i++) pos[i] = (uint32_t)(first + i);
        m = n;
        n = 0; /* (done: skip the row loop) */
    }
    for (size_t i = 0; i < n; i++) {
        size_t r = sc->ix ? sc->ix[i] : first + i;
        if (where) {
            /* the header (and values) of a row 16 ahead: WHERE reads them */
            if (i + 16 < n) __builtin_prefetch(t->rows.items[sc->ix ? sc->ix[i + 16] : first + i + 16]);
            const Row *row = t->rows.items[r];
            int fast = nnum ? num_test(nt, nnum, row->vals) : -1;
            if (fast == 0) continue;
            if (fast == 1) {
                pos[m++] = (uint32_t)r;
                continue;
            }
            ctx->row = row->vals;
            ctx->rowid = row->rowid;
            Value w;
            if (!eval_silent(ctx, where, &w)) {
                usable = false;
                break;
            }
            if (value_truth(w) != 1) continue;
        }
        pos[m++] = (uint32_t)r;
    }
    ctx->row = saved_row;
    ctx->rowid = saved_rowid;
    if (!usable) return true;
    /* the rows without a distance go apart */
    uint32_t *nones = NULL;
    size_t nn = 0;
    /* 2a (vector_scan sq8): bounds from the int8 copy; only rows whose
     * lower bound reaches the k-th upper bound go on (vcache.h) */
    bool sq8 = vector_scan_codes();
    /* fewer rows (a selective WHERE): only when the column's copy exists
     * already (reading 384 int8 bytes per row instead of 1536 f32 ones) */
    VCache *have = sq8 && m >= 512 && m < 16384 && (size_t)k < m && k > 0 && !desc
                       ? vcache_peek(src->t, col, metric == 1)
                       : NULL;
    VCache *vc = have ? have : m >= 16384 && (size_t)k < m && k > 0 && sq8 ? vcache_get(src->t, col, metric == 1) : NULL;
    if (vc && vcache_none(vc)) {
        nones = arena_alloc_raw(ctx->arena, sizeof *nones * (m + 1));
        const size_t with = vcache_split(vc, pos, m, nones);
        nn = m - with;
        m = with;
    }
    if (vc && !desc && (size_t)k < m) {
        /* the k nearest: candidates straight from the cache (a 4-bit pass
         * first where the processor has VNNI, then int8 bounds) */
        size_t n4, kept4, nc = vcache_candidates(vc, q.u.v, q.n, pos, m, (size_t)k, pos, &n4, &kept4);
        if (nc != (size_t)-1) {
            if (n4) {
                plan_note(ctx->db, "VECTOR TOP %lld: 4-bit bounds kept %zu of %zu rows, int8 bounds kept %zu of %zu for exact distances",
                          (long long)k, kept4, n4, nc, m);
            } else {
                plan_note(ctx->db, "VECTOR TOP %lld: int8 bounds kept %zu of %zu rows for exact distances", (long long)k,
                          nc, m);
            }
            m = nc;
        }
    } else if (vc && (size_t)k < m) {
        float *lb = arena_alloc_raw(ctx->arena, sizeof(float) * (m + 1));
        float *ub = arena_alloc_raw(ctx->arena, sizeof(float) * (m + 1));
        if (vcache_bounds(vc, q.u.v, q.n, pos, m, lb, ub)) {
            for (size_t i = 0; i < m; i++) { /* the k smallest of -distance, bounded by [-ub, -lb] */
                float l = lb[i];
                lb[i] = -ub[i];
                ub[i] = -l;
            }
            size_t kk = (size_t)k;
            float *h = arena_alloc_raw(ctx->arena, sizeof(float) * (kk + 1)); /* max-heap of the k smallest ub */
            for (size_t i = 0; i < kk; i++) h[i] = ub[i];
            for (size_t i = kk / 2; i-- > 0;) fheap_down(h, kk, i);
            for (size_t i = kk; i < m; i++) {
                if (ub[i] < h[0]) {
                    h[0] = ub[i];
                    fheap_down(h, kk, 0);
                }
            }
            size_t o = 0;
            for (size_t i = 0; i < m; i++) {
                if (lb[i] <= h[0]) pos[o++] = pos[i];
            }
            plan_note(ctx->db, "VECTOR TOP %lld: int8 bounds kept %zu of %zu rows for exact distances", (long long)k, o, m);
            m = o;
        }
    }
    /* 2: their distances, on every core (memory-bound: 2 threads read
     * ~1.7x the bytes per second of one) */
    VScored *all = arena_alloc_raw(ctx->arena, sizeof *all * (m + 1));
    bool some_none;
    if (!distances(t, col, metric, desc, q, pos, m, all, &some_none)) return true;
    if (some_none) { /* (without the copy they are found only now) */
        nones = arena_alloc_raw(ctx->arena, sizeof *nones * (m + 1));
        size_t with = 0;
        for (size_t i = 0; i < m; i++) {
            if (isnan(all[i].d)) nones[nn++] = all[i].r;
            else all[with++] = all[i];
        }
        m = with;
    }
    if (nn && (capped || (last && m >= (size_t)k))) nn = 0;
    if (nn && has) { /* (WHERE without that term kept them) */
        size_t zero = 0;
        for (size_t i = 0; i < nn; i++) {
            if (t->rows.items[nones[i]]->vals[col].type != VT_NULL) nones[zero++] = nones[i];
        }
        nn = zero;
    }
    if (nn >= (size_t)k && !last) m = 0;
    uint32_t *o = arena_alloc_raw(ctx->arena, sizeof *o * (m + 1));
    size_t no = 0;
    if (m <= (size_t)k) {
        for (size_t i = 0; i < m; i++) o[no++] = all[i].r;
    } else if (k > 0) {
        size_t kk = (size_t)k;
        double *h = arena_alloc_raw(ctx->arena, sizeof *h * kk);
        for (size_t i = 0; i < kk; i++) h[i] = all[i].d;
        for (size_t i = kk / 2; i-- > 0;) vheap_down(h, kk, i);
        for (size_t i = kk; i < m; i++) {
            if (all[i].d < h[0]) {
                h[0] = all[i].d;
                vheap_down(h, kk, 0);
            }
        }
        /* ties with the k-th stay: later ORDER BY terms decide them */
        for (size_t i = 0; i < m; i++) {
            if (all[i].d <= h[0]) o[no++] = all[i].r;
        }
    }
    if (nn) {
        o = join_rows(sc, ctx->arena, o, no, nones, nn);
        no += nn;
        sc->topk_nones = true;
    }
    sc->ix = o;
    sc->ix_n = no;
    sc->next = 0;
    sc->narrowed = true;
    if (((Db *)ctx->db)->plan) {
        const char *iname, *imethod;
        char rb[32];
        if (vindex_find(ctx->db, t, col, metric == 1, &iname, &imethod)) {
            plan_note(ctx->db,
                      "VECTOR TOP %lld BY %s ON %s.%s: exact distances (distance method %s); VECTOR INDEX %s "
                      "(method %s, recall target %s) not used: %s",
                      (long long)k, metric ? "vec_distance_l2" : "vec_distance_cosine", src->name, t->cols[col].name,
                      distance_method()->name, iname, imethod, vector_recall_text(rb, sizeof rb),
                      why ? why : "no index search for this query");
        } else {
            plan_note(ctx->db, "VECTOR TOP %lld BY %s ON %s.%s: exact distances (distance method %s), no vector index",
                      (long long)k, metric ? "vec_distance_l2" : "vec_distance_cosine", src->name, t->cols[col].name,
                      distance_method()->name);
        }
    }
    return true;
}

bool scan_vec_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k) {
    const double target = vector_recall();
    if (sc->topk_exact) vector_recall_set(1);
    const bool ok = vec_topk(sc, s, rcs, ref, k);
    vector_recall_set(target);
    return ok;
}
