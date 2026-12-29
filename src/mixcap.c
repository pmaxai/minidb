#include "mixcap.h"
#include "aggregate.h"
#include "antijoin.h"
#include "astwalk.h"
#include "colcache.h"
#include "cold.h"
#include "functions.h"
#include "groupbest.h"
#include "nearcap.h"
#include "pragma.h"

#include <math.h>
#include <string.h>

enum { LARGE = ROWS_FROM(4096), MOST_ROWS = 1000, DEEP = 24, LOOKS = 256 };

/* Where an expression may be NULL: */
enum { FOR_NULLS = 1, /* a value that it reads is */
       FOR_GAPS = 2 }; /* a row of a LEFT JOIN has no partner */

/* All values of an expression lie from lo to hi; nulls: but for some NULLs. */
typedef struct Range {
    double lo, hi;
    int nulls;
} Range;

/* … of at + by * distance. */
typedef struct Line {
    Range at, by;
} Line;

typedef struct Mix {
    Select *s;
    const SourceList *sl;
    EvalCtx *ctx;
    const Expr *d, *was; /* the distance, and as the query has it */
    int k;         /* the source of the vectors */
    bool nulls;    /* a row without a score comes first */
    uint32_t fills; /* the sources of which a row may be missing */
} Mix;

static Range one(double x) { return (Range){x, x, 0}; }

static Range sum(Range a, Range b) { return (Range){a.lo + b.lo, a.hi + b.hi, a.nulls | b.nulls}; }

static Range negated(Range a) { return (Range){-a.hi, -a.lo, a.nulls}; }

static Range product(Range a, Range b) {
    const double x[4] = {a.lo * b.lo, a.lo * b.hi, a.hi * b.lo, a.hi * b.hi};
    Range p = {x[0], x[0], a.nulls | b.nulls};
    for (int i = 1; i < 4; i++) {
        p.lo = x[i] < p.lo ? x[i] : p.lo;
        p.hi = x[i] > p.hi ? x[i] : p.hi;
    }
    return p;
}

static Range either(Range a, Range b) { return (Range){a.lo < b.lo ? a.lo : b.lo, a.hi > b.hi ? a.hi : b.hi, a.nulls | b.nulls}; }

static bool is_distance(const Expr *e) { return e->kind == EX_FUNC && !e->win && e->fdef && e->nargs == 2 && strncmp(e->fdef->name, "vec_distance_", 13) == 0; }

static bool number_of(Value v, double *x) {
    if (v.type != VT_INT && v.type != VT_REAL) return false;
    *x = v.type == VT_INT ? (double)v.u.i : v.u.r;
    return isfinite(*x);
}

/* Is e the rank of a keyword search, in which no word counts against a row? */
static bool is_rank(const Expr *e) {
    if (e->kind != EX_FTS_AUX || (e->fts_fn != FTS_FN_BM25 && e->fts_fn != FTS_FN_RANK)) return false;
    for (int i = 1; i < e->nargs; i++) {
        const Expr *w = e->args[i];
        double x;
        if (w->kind != EX_LITERAL || !number_of(w->lit, &x) || x < 0) return false;
    }
    return true;
}

/* Is e the same for a row whenever it is worked out, and without queries of
 * its own (but in a distance; *any: there is one)? */
static bool plain(const Expr *e, bool *any) {
    if (!e || e->konst) return true;
    if (is_distance(e)) return *any = true;
    if (is_rank(e)) return true;
    if (e->sub || e->win || e->agg_out || e->rown || e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return false;
    if (e->kind == EX_COLUMN) return !e->depth;
    if (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet)) return false;
    if (!plain(e->a, any) || !plain(e->b, any) || !plain(e->c, any)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!plain(e->args[i], any)) return false;
    }
    return true;
}

static bool nothing(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

/* The rowid of source k, as the query sees it. */
static Expr *rowid_of(const Mix *m, int k) {
    const Source *src = &m->sl->src[k];
    Expr *id = arena_alloc(m->ctx->arena, sizeof *id);
    *id = (Expr){.kind = EX_COLUMN, .name = "rowid", .col = m->sl->n > 1 ? src->base + src->t->ncols : -1, .aff = AFF_INTEGER, .bound = true, .off = m->d->off, .end = m->d->end};
    return id;
}

/* The first rows of s in the order of `by` (the distance, or a rank), those with
 * the least first: their scores, that, and rowids in the table of source k. */
static bool first_rows(const Mix *m, const Expr *score, const Expr *by, int k, int64_t most, RowHold *h, DbError *err) {
    Arena *a = m->ctx->arena;
    Select *q = best_copy(a, m->s, m->s->where);
    ResultCol *rcs = arena_alloc(a, sizeof *rcs * 3);
    int *ref = arena_alloc(a, sizeof *ref);
    rcs[0] = (ResultCol){(Expr *)score, NULL, "score"};
    rcs[1] = (ResultCol){(Expr *)by, NULL, "by"};
    rcs[2] = (ResultCol){rowid_of(m, k), NULL, "id"};
    ref[0] = 1;
    q->order = arena_alloc(a, sizeof *q->order);
    q->order[0] = (OrderTerm){.e = (Expr *)by, .nulls = m->nulls ? 1 : 2};
    q->norder = 1;
    q->best_only = by == m->d && m->sl->src[k].t->origin;
    ReadySelect r = {.of = q, .sl = m->sl, .rcs = rcs, .ncols = 3, .ref = ref};
    EvalCtx ctx = *m->ctx;
    ctx.sel = q;
    ctx.err = err;
    RowSink none = {.err = err};
    row_hold(h, &none, a, 3);
    h->sink.begin = nothing;
    /* (rows in the file: what counts is which ones are found, so a search that may miss some is none) */
    const double target = vector_recall();
    if (m->sl->src[k].t->origin) vector_recall_set(1);
    const bool ok = ready_rows(q, &r, &ctx, most, 0, &h->sink) && !err->set;
    vector_recall_set(target);
    return ok;
}

static bool ranked(const Expr *e) {
    if (!e || is_distance(e)) return false;
    if (is_rank(e) || ranked(e->a) || ranked(e->b) || ranked(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (ranked(e->args[i])) return true;
    }
    return false;
}

/* … then it is 0 at the most, and at least that of the best row. */
static bool rank_range(Mix *m, const Expr *e, Range *x) {
    RowHold h;
    DbError scratch = {0};
    Scan sc;
    scan_init(&sc, m->sl, m->s->from, m->ctx);
    bool ok = first_rows(m, e, e, m->k, 1, &h, &scratch) && h.rows.len == 1 && number_of(h.rows.items[0][0], &x->lo) && x->lo <= 0;
    x->hi = 0;
    x->nulls = m->fills ? FOR_GAPS : 0;
    row_hold_free(&h);
    cold_unfill(&sc);
    return ok;
}

/* SELECT count(e), count(*), min(e), max(e) FROM the table of source k; x NULL:
 * the first two alone, are there NULLs? */
static bool ask_range(const Mix *m, const Expr *e, int k, Range *x) {
    static const char *const name[4] = {"count", "count", "min", "max"};
    const int n = x ? 4 : 2;
    Arena *a = m->ctx->arena;
    Db *db = m->ctx->db;
    const Source *src = &m->sl->src[k];
    const FromItem *it = &m->s->from[k];
    const Table *t = src->t;
    if (src->lateral || t->stream || t->gen || t->auto_index || t->fts || !it->name || it->sub || it->is_func || it->names) return false;
    Select *q = select_alone(a, it, NULL);
    q->cols = arena_alloc(a, sizeof *q->cols * 4);
    for (q->ncols = 0; q->ncols < n; q->ncols++) {
        Expr *f = arena_alloc(a, sizeof *f);
        *f = (Expr){.kind = EX_FUNC, .name = name[q->ncols], .star_arg = q->ncols == 1, .nargs = q->ncols != 1};
        if (f->nargs) {
            f->args = arena_alloc(a, sizeof *f->args);
            f->args[0] = access_rebased(a, e, src);
            columns_numbered(f->args[0]);
        }
        q->cols[q->ncols] = (ResultCol){f, NULL, "x"};
    }
    RowHold h;
    DbError scratch = {0};
    RowSink none = {.err = &scratch};
    row_hold(&h, &none, a, n);
    h.sink.begin = nothing;
    const uint64_t colds = db->cold_uses;
    bool ok = run_select(db, q, &h.sink, &scratch, NULL) && !scratch.set && h.rows.len == 1;
    cold_release(db, colds);
    const Value *v = ok ? h.rows.items[0] : NULL;
    const bool nulls = !ok || v[0].u.i < v[1].u.i;
    if (ok && x) {
        x->nulls = nulls ? FOR_NULLS : 0;
        ok = number_of(v[2], &x->lo) && number_of(v[3], &x->hi); /* (a text comes after all numbers) */
    }
    row_hold_free(&h);
    return x ? ok : nulls;
}

/* … and where the join has no row of the only source that e reads? */
static bool with_gap(const Mix *m, const Expr *e, int k, Range *x) {
    if (!(m->fills >> k & 1)) return true;
    EvalCtx ctx = *m->ctx;
    ctx.row = arena_alloc(ctx.arena, sizeof(Value) * ((size_t)m->sl->width + 1)); /* (NULLs) */
    Value v;
    double r;
    if (!eval_quiet(&ctx, e, &v)) return false;
    if (v.type == VT_NULL) {
        x->nulls |= FOR_GAPS;
        return true;
    }
    if (!number_of(v, &r)) return false;
    *x = either(*x, one(r));
    return true;
}

/* A column's range. */
static bool column_range(const Mix *m, const Expr *e, int k, Range *x) {
    Table *t = m->sl->src[k].t;
    const int c = access_level_col(m->sl, k, e);
    ColView v;
    if (c < 0 || c >= t->ncols || t->origin || t->gen || t->stream || !colcache_view(t, c, &v) || !v.n) return ask_range(m, e, k, x);
    size_t count[5];
    colcache_kinds(&v, NULL, 0, v.n, count);
    x->nulls = count[0] ? FOR_NULLS : 0;
    if (count[3] || count[4] || !(count[1] || count[2])) return false;
    x->lo = INFINITY, x->hi = -INFINITY;
    if (count[1] == v.n) {
        int64_t lo = INT64_MAX, hi = INT64_MIN;
        for (size_t i = 0; i < v.n; i++) lo = v.iv[i] < lo ? v.iv[i] : lo;
        for (size_t i = 0; i < v.n; i++) hi = v.iv[i] > hi ? v.iv[i] : hi;
        x->lo = (double)lo, x->hi = (double)hi;
    }
    for (size_t i = 0; i < v.n && count[1] < v.n; i++) {
        double r;
        if (!v.kind[i]) continue;
        memcpy(&r, &v.iv[i], sizeof r);
        if (v.kind[i] == 1) r = (double)v.iv[i];
        x->lo = r < x->lo ? r : x->lo;
        x->hi = r > x->hi ? r : x->hi;
    }
    return isfinite(x->lo) && isfinite(x->hi);
}

/* May a column in e be NULL, and why? */
static int any_null(const Mix *m, const Expr *e) {
    if (!e) return 0;
    if (e->kind == EX_LITERAL) return e->lit.type == VT_NULL ? FOR_NULLS : 0;
    if (e->kind == EX_COLUMN) {
        const int k = access_src_of_col(m->sl, e->col), c = k < 0 ? -1 : access_level_col(m->sl, k, e);
        Table *t = k < 0 ? NULL : m->sl->src[k].t;
        ColView v;
        size_t count[5];
        if (!t || c < 0) return FOR_NULLS;
        const int gaps = m->fills >> k & 1 ? FOR_GAPS : 0;
        if (c == t->ncols || c == t->ipk || t->cols[c].not_null) return gaps;
        if (t->origin || t->gen || t->stream || !colcache_view(t, c, &v)) return gaps | (ask_range(m, e, k, NULL) ? FOR_NULLS : 0);
        colcache_kinds(&v, NULL, 0, v.n, count);
        return gaps | (count[0] ? FOR_NULLS : 0);
    }
    if (is_distance(e)) return 0; /* (looked at apart) */
    if (e->kind != EX_UNARY && e->kind != EX_BINARY && e->kind != EX_IN && e->kind != EX_BETWEEN && e->kind != EX_LIKE) return FOR_NULLS;
    int nulls = any_null(m, e->a) | any_null(m, e->b) | any_null(m, e->c);
    for (int i = 0; i < e->nargs; i++) nulls |= any_null(m, e->args[i]);
    return nulls;
}

static bool is_test(const Expr *e) {
    if (e->kind == EX_IN || e->kind == EX_BETWEEN || e->kind == EX_LIKE || (e->kind == EX_UNARY && e->op == OP_NOT)) return true;
    return e->kind == EX_BINARY && (e->op == OP_AND || e->op == OP_OR || e->op == OP_IS || e->op == OP_ISNOT || (e->op >= OP_EQ && e->op <= OP_GE));
}

static bool is_real(const Expr *e) {
    return (e->kind == EX_LITERAL && e->lit.type == VT_REAL) || (e->kind == EX_COLUMN && e->aff == AFF_REAL) || (e->kind == EX_CAST && e->cast_aff == AFF_REAL) ||
           (e->kind == EX_BINARY && e->op >= OP_ADD && e->op <= OP_DIV && (is_real(e->a) || is_real(e->b)));
}

static bool line_of(Mix *m, const Expr *e, int depth, Line *x);

/* One of the arms of a CASE, or of the arguments of coalesce() and the like. */
static bool arm_of(Mix *m, const Expr *e, int depth, bool first, Line *x) {
    Line l;
    if (!line_of(m, e, depth + 1, &l)) return false;
    *x = first ? l : (Line){either(x->at, l.at), either(x->by, l.by)};
    return true;
}

static bool call_of(Mix *m, const Expr *e, int depth, bool any, Line *x) {
    const char *f = e->fdef->name;
    if (strcmp(f, "round") == 0) {
        Value v = v_int(0);
        double n = 0;
        if (!line_of(m, e->args[0], depth + 1, x) || (e->nargs > 1 && (!e->args[1]->konst || !eval_quiet(m->ctx, e->args[1], &v) || !number_of(v, &n)))) return false;
        const double half = 0.5000001 * pow(10, n < 0 ? 0 : n > 15 ? -15 : -trunc(n));
        x->at.lo -= half;
        x->at.hi += half;
        return true;
    }
    const bool iif = (strcmp(f, "iif") == 0 || strcmp(f, "if") == 0) && e->nargs == 3;
    if (iif || strcmp(f, "coalesce") == 0 || strcmp(f, "ifnull") == 0 || ((strcmp(f, "min") == 0 || strcmp(f, "max") == 0) && e->nargs > 1)) {
        const bool first = !iif && *f != 'm'; /* (coalesce, ifnull: the first that is not NULL) */
        bool some = false;
        for (int i = iif; i < e->nargs; i++) {
            Line l;
            if (!line_of(m, e->args[i], depth + 1, &l)) return false;
            some = some || !(l.at.nulls | l.by.nulls);
            *x = i == iif ? l : (Line){either(x->at, l.at), either(x->by, l.by)};
        }
        if (first && some) x->at.nulls = x->by.nulls = 0;
        return true;
    }
    const uint32_t reads = access_reads(m->sl, e);
    x->by = one(0);
    const int k = __builtin_ctz(reads);
    return !any && !(reads & (reads - 1)) && ask_range(m, e, k, &x->at) && with_gap(m, e, k, &x->at);
}

static bool line_of(Mix *m, const Expr *e, int depth, Line *x) {
    bool any = false;
    Line a, b;
    if (depth > DEEP || !plain(e, &any)) return false;
    x->by = one(0);
    if (is_distance(e)) {
        *x = (Line){one(0), one(1)};
        return expr_alike(e, m->was);
    }
    if (is_rank(e)) return rank_range(m, e, &x->at);
    const uint32_t reads = any ? 1 : access_reads(m->sl, e);
    if (!reads) {
        Value v;
        if (!eval_quiet(m->ctx, e, &v) || !number_of(v, &x->at.lo)) return false;
        x->at = one(x->at.lo);
        return true;
    }
    if (e->kind == EX_COLUMN) return column_range(m, e, __builtin_ctz(reads), &x->at) && with_gap(m, e, __builtin_ctz(reads), &x->at);
    if (is_test(e)) {
        x->at = (Range){0, 1, m->nulls ? any_null(m, e) : 0};
        return true;
    }
    if (e->kind == EX_UNARY && e->op == OP_NEG) {
        if (!line_of(m, e->a, depth + 1, &a)) return false;
        *x = (Line){negated(a.at), negated(a.by)};
        return true;
    }
    if (e->kind == EX_BINARY && e->op >= OP_ADD && e->op <= OP_DIV) {
        if (!line_of(m, e->a, depth + 1, &a) || !line_of(m, e->b, depth + 1, &b)) return false;
        if (e->op == OP_ADD || e->op == OP_SUB) {
            const bool minus = e->op == OP_SUB;
            *x = (Line){sum(a.at, minus ? negated(b.at) : b.at), sum(a.by, minus ? negated(b.by) : b.by)};
            return true;
        }
        const bool left = a.by.lo != 0 || a.by.hi != 0, right = b.by.lo != 0 || b.by.hi != 0; /* (where is the distance?) */
        if ((left && right) || (right && e->op == OP_DIV)) return false;
        if (e->op == OP_DIV) { /* (1 / b falls on either side of 0) */
            if (b.at.lo <= 0 && b.at.hi >= 0) return false;
            b.at = (Range){1 / b.at.hi, 1 / b.at.lo, b.at.nulls};
        }
        *x = right ? (Line){product(b.at, a.at), product(b.by, a.at)} : (Line){product(a.at, b.at), product(a.by, b.at)};
        if (e->op == OP_DIV && !left && !is_real(e)) x->at.lo -= 1, x->at.hi += 1; /* (whole numbers: cut off) */
        return true;
    }
    if (e->kind == EX_CASE && !e->rown) {
        if (!e->b && m->nulls) return false; /* (no ELSE: NULL) */
        for (int i = 1; i < e->nargs; i += 2) {
            if (!arm_of(m, e->args[i], depth, i == 1, x)) return false;
        }
        return !e->b || arm_of(m, e->b, depth, e->nargs < 2, x);
    }
    return e->kind == EX_FUNC && e->fdef && call_of(m, e, depth, any, x);
}

static const Expr *first_distance(const Expr *e) {
    if (!e || is_distance(e)) return e;
    const Expr *d = first_distance(e->a);
    if (!d) d = first_distance(e->b);
    if (!d) d = first_distance(e->c);
    for (int i = 0; i < e->nargs && !d; i++) d = first_distance(e->args[i]);
    return d;
}

/* The source of the vectors, a large table, that the distance to one vector is
 * of: -1: it is not such a distance. */
static int vectors_of(Mix *m) {
    const Expr *d = m->d;
    if (!check_unrun(m->ctx, (Expr *)d)) return -1; /* (a subquery is bound first: it says what it reads) */
    for (int i = 0; i < 2; i++) {
        const Expr *v = d->args[i], *q = d->args[1 - i];
        const int k = v->kind == EX_COLUMN && !v->depth && v->col >= 0 ? access_src_of_col(m->sl, v->col) : -1;
        if (k < 0) continue;
        const Source *src = &m->sl->src[k];
        const int c = access_level_col(m->sl, k, v);
        if (c < 0 || c >= src->t->ncols || !src->t->cols[c].vec_dims || src->lateral || src->t->stream || src->t->gen || src->t->auto_index || table_rows(src->t) < LARGE) continue;
        Value to;
        if (access_reads(m->sl, q) || !eval_quiet(m->ctx, q, &to) || (to.type != VT_VECTOR && to.type != VT_TEXT)) return -1;
        Arena *a = m->ctx->arena; /* (with the vector in place of what gives it) */
        Expr *own = arena_alloc(a, sizeof *own), *lit = arena_alloc(a, sizeof *lit);
        *lit = (Expr){.kind = EX_LITERAL, .lit = value_copy(a, to), .konst = true, .bound = true, .off = q->off, .end = q->end};
        *own = *d;
        own->cache = NULL;
        own->args = arena_alloc(a, sizeof *own->args * 2);
        own->args[i] = (Expr *)v;
        own->args[1 - i] = lit;
        m->was = d;
        m->d = own;
        return k;
    }
    return -1;
}

static Expr *number(Arena *a, const Expr *at, double x) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_LITERAL, .lit = v_real(x), .konst = true, .bound = true, .off = at->off, .end = at->end};
    return e;
}

/* The nth smallest (or largest) of the first column. */
static bool nth_score(const RowHold *h, size_t n, bool down, Arena *a, double *x) {
    double *v = arena_alloc_raw(a, sizeof *v * (h->rows.len + 1));
    if (h->rows.len < n) return false;
    for (size_t i = 0; i < h->rows.len; i++) {
        if (!number_of(h->rows.items[i][0], &v[i])) return false;
        if (down) v[i] = -v[i];
    }
    for (size_t i = 0; i < n; i++) {
        size_t least = i;
        for (size_t j = i + 1; j < h->rows.len; j++) least = v[j] < v[least] ? j : least;
        const double t = v[i];
        v[i] = v[least];
        v[least] = t;
    }
    *x = v[n - 1];
    return true;
}

/* About which share of the table of source k is no farther than that. */
static double share_within(const Mix *m, int k, double far) {
    const Source *src = &m->sl->src[k];
    const Table *t = src->t;
    if (t->origin || !t->rows.len) return 0; /* (a look at some would cost too much there) */
    Expr *d = access_rebased(m->ctx->arena, m->d, src);
    EvalCtx ctx = *m->ctx;
    size_t n = 0, in = 0;
    for (size_t i = 0; i < t->rows.len; i += t->rows.len / LOOKS + 1, n++) {
        Value v;
        ctx.row = t->rows.items[i]->vals;
        ctx.rowid = t->rows.items[i]->rowid;
        in += eval_quiet(&ctx, d, &v) && v.type == VT_REAL && v.u.r <= far;
    }
    return (double)in / (double)n;
}

/* rowid IN (those of the rows h that are no farther than that) of source k. */
static Expr *known_rows(const Mix *m, int k, const RowHold *h, double far) {
    Arena *a = m->ctx->arena;
    Expr *x = arena_alloc(a, sizeof *x), *lit = arena_alloc(a, sizeof *lit * (h->rows.len + 1));
    *x = (Expr){.kind = EX_IN, .a = rowid_of(m, k), .args = arena_alloc(a, sizeof *x->args * (h->rows.len + 1)), .in = arena_alloc(a, sizeof *x->in), .off = m->d->off, .end = m->d->end, .bound = true};
    for (size_t i = 0; i < h->rows.len; i++) {
        const Value *v = h->rows.items[i];
        if (v[1].type != VT_REAL || v[1].u.r > far) continue;
        lit[x->nargs] = (Expr){.kind = EX_LITERAL, .lit = v[2], .konst = true, .bound = true, .off = m->d->off, .end = m->d->end};
        x->args[x->nargs] = &lit[x->nargs];
        x->nargs++;
    }
    bind_collation(x);
    return x;
}

/* What the rows of the result, the first `first` ones, have in common: a bound
 * on their distance, or (the table is in the file) they are among the nearest
 * that a search there finds; NULL: that is not to be said, or no help. */
static Expr *in_common(const Mix *m, const Line *l, const Expr *score, bool down, size_t first, int k, Scan *sc) {
    Arena *a = m->ctx->arena;
    const bool cold = m->sl->src[k].t->origin != NULL;
    const int64_t most = 4 * (int64_t)first + 32;
    RowHold h;
    DbError scratch = {0};
    double last = 0;
    const bool ok = first_rows(m, score, m->d, k, most, &h, &scratch) && nth_score(&h, first, down, a, &last) && h.rows.items[0][1].type == VT_REAL;
    const double seen = !ok ? 0 : (int64_t)h.rows.len < most ? INFINITY : h.rows.items[h.rows.len - 1][1].u.r;
    const double over = ok ? last - l->at.lo : 0, exact = over / (over >= 0 ? l->by.lo : l->by.hi), far = exact + 1e-9 * (fabs(exact) + 1);
    Expr *in = ok && cold && far < seen ? known_rows(m, k, &h, far) : NULL;
    row_hold_free(&h);
    cold_unfill(sc);
    if (in || !ok || !isfinite(far) || (far > seen && share_within(m, k, far) > 0.1)) return in;
    Expr *cap = arena_alloc(a, sizeof *cap);
    *cap = (Expr){.kind = EX_BINARY, .op = OP_LE, .a = (Expr *)m->d, .b = number(a, score, far), .bound = true, .off = score->off, .end = score->end};
    return cap;
}

/* How many rows the keyword searches among the sources find, the fewest of
 * them; INFINITY: there is none. */
static double rows_found(const Mix *m, Scan *sc) {
    Arena *a = m->ctx->arena;
    Db *db = m->ctx->db;
    double least = INFINITY;
    for (int d = 0; d < m->sl->n && m->sl->n > 1; d++) {
        if (!m->sl->src[d].t->fts) continue;
        Expr *own = select_alone_terms(sc, d), *f = arena_alloc(a, sizeof *f);
        if (!own) return 0;
        Select *q = select_alone(a, &m->s->from[d], own);
        *f = (Expr){.kind = EX_FUNC, .name = "count", .star_arg = true};
        q->cols = arena_alloc(a, sizeof *q->cols);
        q->cols[0] = (ResultCol){f, NULL, "n"};
        q->ncols = 1;
        RowHold h;
        DbError scratch = {0};
        RowSink none = {.err = &scratch};
        row_hold(&h, &none, a, 1);
        h.sink.begin = nothing;
        const uint64_t colds = db->cold_uses;
        const bool ok = run_select(db, q, &h.sink, &scratch, NULL) && !scratch.set && h.rows.len == 1;
        cold_release(db, colds);
        const double n = ok ? (double)h.rows.items[0][0].u.i : 0;
        row_hold_free(&h);
        least = n < least ? n : least;
    }
    return least;
}

/* Has every row of the first table of `a LEFT JOIN b ON x = y` its partner? */
static bool all_partners(const Mix *m) {
    Arena *a = m->ctx->arena;
    const Expr *on = m->sl->n == 2 ? m->s->from[1].on : NULL;
    const Source *src = &m->sl->src[1];
    if (!on || on->kind != EX_BINARY || on->op != OP_EQ || src->t->norowid || src->t->fts) return false;
    Expr *gap = arena_alloc(a, sizeof *gap), *null = arena_alloc(a, sizeof *null), *all = arena_alloc(a, sizeof *all);
    *null = (Expr){.kind = EX_LITERAL, .lit = v_null(), .konst = true, .bound = true, .off = on->off, .end = on->end};
    *gap = (Expr){.kind = EX_BINARY, .op = OP_IS, .a = rowid_of(m, 1), .b = null, .bound = true, .off = on->off, .end = on->end};
    *all = (Expr){.kind = EX_FUNC, .name = "count", .star_arg = true, .off = on->off, .end = on->end};
    ResultCol *rc = arena_alloc(a, sizeof *rc);
    *rc = (ResultCol){all, NULL, "n"};
    Select *q = best_copy(a, m->s, best_also(a, m->s->where, gap));
    q->cols = rc;
    q->ncols = 1;
    q->norder = 0;
    q->limit = q->offset = NULL;
    ReadySelect r = {.of = q, .sl = m->sl, .rcs = rc, .ncols = 1, .ref = arena_alloc(a, sizeof(int)), .grouped = true};
    EvalCtx ctx = *m->ctx;
    DbError scratch = {0};
    ctx.sel = q;
    ctx.err = &scratch;
    RowSink none = {.err = &scratch};
    RowHold h;
    row_hold(&h, &none, a, 1);
    h.sink.begin = nothing;
    AntiJoin *x = arena_alloc(a, sizeof *x);
    const bool ok = anti_join(q, &r, &ctx, x) && ready_rows(x->s, &x->r, &x->ctx, -1, 0, &h.sink) && !scratch.set && h.rows.len == 1 && h.rows.items[0][0].u.i == 0;
    row_hold_free(&h);
    Scan sc;
    scan_init(&sc, m->sl, m->s->from, m->ctx);
    cold_unfill(&sc);
    return ok;
}

/* Is the first search worth it? */
static bool worth(const Mix *m, Scan *sc, int k, const Expr *e) {
    enum { NUMBERS = ROWS_FROM(3000000), RANKED = ROWS_FROM(12000000) };
    const Source *src = &m->sl->src[k];
    const Table *t = src->t;
    const Expr *v = m->d->args[0]->kind == EX_COLUMN ? m->d->args[0] : m->d->args[1];
    const int c = access_level_col(m->sl, k, v);
    const double found = rows_found(m, sc); /* (their distances are worked out one by one, or, with some of them in the file, looked up) */
    if (t->origin) return !t->norowid && found > (double)table_rows(t) / 4 && (vindex_on_column(m->ctx->db, t->origin->name, c) || (double)table_rows(t) * (double)t->cols[c].vec_dims >= NUMBERS);
    if (found * (double)t->cols[c].vec_dims < (ranked(e) ? RANKED : NUMBERS)) return false;
    double some = 1;
    for (int i = 0; i < m->sl->n && m->sl->n > 1; i++) {
        if (!i || !sc->fills[i]) some *= share_kept(m->ctx, &m->sl->src[i], access_own_plain(sc, i));
    }
    if (m->sl->n == 1 && !expr_has_subquery(m->s->where)) some = share_kept(m->ctx, src, m->s->where);
    return some * (double)table_rows(t) * (double)t->cols[c].vec_dims >= NUMBERS; /* (else all distances are worked out as soon) */
}

bool mixed_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done) {
    const Db *db = ctx->db;
    const SourceList *sl = r->sl;
    *done = false;
    if (!sl->n || s->correlated || db->dry || db->plan || limit <= 0 || limit > MOST_ROWS || offset > MOST_ROWS - limit || !s->norder || !r->ref || s->distinct || r->grouped || r->wins.len || r->embeds) return true;
    const Expr *e = r->ref[0] >= 0 ? r->rcs[r->ref[0]].e : s->order[0].e;
    const OrderTerm *o = &s->order[0];
    bool any = false;
    if (e->kind == EX_COLUMN || is_distance(e) || !plain(e, &any) || !any) return true;
    Score known;
    if (score_of(ctx, e, &known)) return true; /* (the order of the distances) */
    Mix m = {.s = s, .sl = sl, .ctx = ctx, .d = first_distance(e), .nulls = o->nulls ? o->nulls == 1 : !o->desc};
    const int k = m.k = vectors_of(&m);
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    if (k < 0 || sc.rj || (sl->n > 1 && k && sc.fills[k])) return true;
    if (sl->n > 1) access_terms(&sc, s->where);
    for (int i = 1; i < sl->n; i++) m.fills |= sc.fills[i] ? 1u << i : 0;
    Line l;
    if (!worth(&m, &sc, k, e) || !line_of(&m, e, 0, &l)) return true;
    const int nulls = m.nulls ? l.at.nulls | l.by.nulls : 0;
    if (nulls & FOR_NULLS || (nulls && !all_partners(&m))) return true;
    if (o->desc) l = (Line){negated(l.at), negated(l.by)};
    if (!(l.by.lo > 0) || !isfinite(l.at.lo) || !isfinite(l.by.hi)) return true;
    Expr *in = in_common(&m, &l, e, o->desc, (size_t)(limit + offset), k, &sc), *where = s->where;
    if (!in) return true;
    RowHold h;
    row_hold(&h, sink, ctx->arena, r->ncols);
    s->where = best_also(ctx->arena, where, in);
    const bool ok = ready_rows(s, r, ctx, limit, offset, &h.sink);
    s->where = where;
    *done = !ok || (int64_t)h.rows.len == limit;
    if (ok && *done) return row_hold_give(&h);
    row_hold_free(&h);
    if (ok) cold_unfill(&sc);
    return ok;
}
