/* Correlated subqueries that bounds on one value, equalities, or both link
 * to the query around them, for all of its rows at once (select_int.h):
 *
 *   EXISTS (SELECT 1 FROM t b WHERE b.k = a.k AND b.x > a.x)
 *   (SELECT sum(b.n) FROM t b WHERE b.k = a.k AND b.x <= a.x)
 *   (SELECT b.n FROM t b WHERE b.k = a.k AND b.x < a.x ORDER BY b.x DESC LIMIT 1)
 *   (SELECT b.n FROM t b WHERE b.k = a.k AND b.day = a.day - 1)
 *
 * The rows that pass the rest of WHERE are read once and sorted by x under
 * each list of keys. The rows a subquery asks for then lie together:
 * whether there are any, the first or last of them, and what count, sum,
 * total, avg, min and max say of all up to one (or from one on) is found by
 * a binary search. An answer that could be another when SQLite reads the
 * rows in its order (a sum of reals that is not surely rounded alike, two
 * rows that are both the last, or both of the keys) is not given: that subquery runs.
 *
 * Ownership: the statement arena has all but the numbers of the keys and
 * their rows' places (SubHeap, sub_groups_free). */
#include "colindex.h"
#include "functions.h"
#include "keysort.h"
#include "narrow_int.h"
#include "select_int.h"
#include "xvals.h"

#include <math.h>
#include <string.h>

enum { LINKS = 8, CALLS = 8, TERMS = 16, MOST_ROWS = 4 << 20 };

/* A side of a comparison that is the subquery's own, and the other one, as
 * the query around it reads it. */
typedef struct Link {
    const Expr *own;
    Expr *out;    /* NULL: none */
    int coll;
    int aff;      /* … of own */
    int converts; /* values of own that the comparison would convert (XV_…): there must be none */
} Link;

/* Of the rows so far: how many, and their sum. */
typedef struct Running {
    int64_t n, sum;
    double hi, lo;    /* the sum as two doubles, */
    double size;      /* … of the absolute values, */
    int grid;         /* … all are multiples of 2^grid */
    bool reals, lost; /* lost: not to be said */
    Value best;
} Running;

typedef struct SubRanges {
    enum { NEVER, WAITING, DONE } state;
    enum { ANY_ROW, AGGREGATES, ONE_ROW } what;
    int64_t worth;       /* so many nanoseconds of runs one by one cost as much */
    bool tried;
    Link key[LINKS];
    int nkey;
    const Expr *x;       /* the value with bounds (NULL: none) */
    Link lo, hi, ne;     /* … x > (>=) lo.out, x < (<=) hi.out, x <> ne.out */
    bool lo_strict, hi_strict;
    int xcoll;
    Expr *rest;
    const Expr *call[CALLS];
    AggKind kind[CALLS];
    int ncall;
    bool ends;           /* only the least and the greatest x of a key are kept */
    bool parts;          /* sums and counts up to each x: what lies between two is their difference */
    OrderTerm more[CALLS]; /* ONE_ROW: the order of rows with the same x */
    int nmore;
    bool last;           /* … the last one is asked for */
    /* the rows, while they are read */
    Arena *a;
    int width;           /* values of a row: x, then those of the calls, or the row's value and `more` */
    VEC(uint32_t) of;    /* … its key's number */
    VEC(Value) row;
    /* DONE */
    SubHeap heap;
    size_t nkeys;
    size_t *start;       /* per key its first entry (one more at the end); an entry is a value of x */
    Value *xs;
    Value *vals;         /* … ncall each, or one */
    int64_t *cum;        /* parts: … count and sum of the key's rows up to it, per call */
    bool *lost;          /* … not to be said: the subquery has to run */
    Value none[CALLS];   /* the calls' values without any row */
    Value out;           /* the last result */
} SubRanges;

/* The entries [from, to) of one key, which begins at base (<>: but not
 * those in [but, but_to)). */
typedef struct Span {
    size_t base, from, to, but, but_to;
} Span;

/* ---- what links it ---- */

/* e with the columns of the query around it as its own; NULL: it reads
 * others, or is not the same each time. *any: it reads one. */
static Expr *from_outside(Arena *a, const Expr *e, bool *any) {
    if (e->sub || e->win || e->agg || e->agg_out || e->nagg_order || e->kind == EX_MATCH || e->kind == EX_FTS_AUX || e->kind == EX_STAR || e->kind == EX_ROW) return NULL;
    if (e->kind == EX_COLUMN && e->depth != 1) return NULL;
    if (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet)) return NULL;
    Expr *c = arena_alloc(a, sizeof *c);
    *c = *e;
    if (e->kind == EX_COLUMN) {
        *any = true;
        c->depth = 0;
    }
    if ((e->a && !(c->a = from_outside(a, e->a, any))) || (e->b && !(c->b = from_outside(a, e->b, any))) || (e->c && !(c->c = from_outside(a, e->c, any)))) return NULL;
    if (e->nargs) c->args = arena_alloc(a, sizeof *c->args * (size_t)e->nargs);
    for (int i = 0; i < e->nargs; i++) {
        if (!(c->args[i] = from_outside(a, e->args[i], any))) return NULL;
    }
    return c;
}

/* The same each time it is computed for a row. */
static bool steady(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet)) return false;
    if (e->agg || e->kind == EX_MATCH || e->kind == EX_FTS_AUX || !steady(e->a) || !steady(e->b) || !steady(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!steady(e->args[i])) return false;
    }
    return true;
}

static bool link_of(Arena *a, const Expr *own, const Expr *other, int coll, bool constant, Link *l) {
    bool any = false;
    if (own->konst || !sub_local(own) || !steady(own) || own->kind == EX_ROW) return false;
    while (own->kind == EX_COLLATE) own = own->a;
    Expr *out = from_outside(a, other, &any);
    if (!out || !(any || (constant && other->konst))) return false;
    const int aff = expr_affinity_of(own);
    *l = (Link){.own = own, .out = out, .coll = coll, .aff = aff, .converts = narrow_converts(out, aff)};
    return true;
}

/* own <op> other is one of the bounds; false: there is one like it. */
static bool bound(SubRanges *g, Arena *a, const Expr *own, OpKind op, const Expr *other, int coll, bool constant) {
    Link l;
    if (!link_of(a, own, other, coll, constant, &l)) return false;
    if (g->x && (coll != g->xcoll || !xpath_same(l.own, g->x, 0))) return false;
    Link *at = op == OP_NE ? &g->ne : op == OP_GT || op == OP_GE ? &g->lo : &g->hi;
    if (at->out || (g->x && (op == OP_NE || g->ne.out))) return false;
    g->x = l.own;
    g->xcoll = coll;
    *at = l;
    if (op == OP_GT) g->lo_strict = true;
    if (op == OP_LT) g->hi_strict = true;
    return true;
}

static OpKind turned(OpKind op) { return op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : op == OP_GE ? OP_LE : op; }

/* A term of WHERE. */
static bool linked(SubRanges *g, Arena *a, Expr *w) {
    if (sub_local(w)) {
        if (!steady(w)) return false;
        if (g->rest) {
            Expr *both = arena_alloc(a, sizeof *both);
            *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = g->rest, .b = w, .off = w->off};
            w = both;
        }
        g->rest = w;
        return true;
    }
    if (w->rown || w->negated) return false;
    if (w->kind == EX_BETWEEN) return bound(g, a, w->a, OP_GE, w->b, w->coll_lo, true) && bound(g, a, w->a, OP_LE, w->c, w->coll_hi, true);
    if (w->kind != EX_BINARY) return false;
    if (w->op == OP_EQ) {
        if (g->nkey == LINKS) return false;
        Link *l = &g->key[g->nkey++];
        return link_of(a, w->a, w->b, w->coll, false, l) || link_of(a, w->b, w->a, w->coll, false, l);
    }
    if (w->op != OP_NE && !(w->op >= OP_LT && w->op <= OP_GE)) return false;
    return bound(g, a, w->a, w->op, w->b, w->coll, false) || bound(g, a, w->b, turned(w->op), w->a, w->coll, false);
}

static bool terms(SubRanges *g, Arena *a, Expr *w, int *n) {
    if (w->kind == EX_BINARY && w->op == OP_AND) return terms(g, a, w->a, n) && terms(g, a, w->b, n);
    return ++*n <= TERMS && linked(g, a, w);
}

/* The calls of e, whose value is one of the group alone. */
static bool calls_of(SubRanges *g, Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN || e->sub || e->win || e->kind == EX_STAR || e->agg_out || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return false;
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) {
        const AggKind k = aggregate_kind(e);
        if (k > AGG_MAX || e->distinct || e->nagg_order || g->ncall == CALLS) return false;
        const Expr *arg = k == AGG_COUNT_STAR || !e->nargs ? NULL : e->args[0];
        if (arg && (!sub_local(arg) || !steady(arg) || ((k == AGG_MIN || k == AGG_MAX) && expr_collation(arg)))) return false;
        g->kind[g->ncall] = arg ? k : AGG_COUNT_STAR;
        g->call[g->ncall++] = e;
        e->agg = g->ncall; /* (as group.c numbers them) */
        return true;
    }
    if (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet)) return false;
    if (!calls_of(g, e->a) || !calls_of(g, e->b) || !calls_of(g, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!calls_of(g, e->args[i])) return false;
    }
    return true;
}

static bool one(const Expr *e) { return e->kind == EX_LITERAL && !e->bound && e->lit.type == VT_INT && e->lit.u.i == 1; }

/* ORDER BY x [DESC], … LIMIT 1: the first or the last row by x. Or the only
 * one of several keys (of one, the index on its column finds it). */
static bool one_row(SubRanges *g, const Select *sub) {
    if (!sub->norder && g->nkey > 1 && !g->x && !sub->distinct && (!sub->limit || one(sub->limit)) && sub_local(sub->cols[0].e) && steady(sub->cols[0].e)) {
        g->what = ONE_ROW;
        return true;
    }
    if (sub->norder < 1 || sub->norder > CALLS || !sub->limit || !one(sub->limit) || sub->distinct) return false;
    if (!sub->order_ref || sub->ref_order != sub->order || !sub_local(sub->cols[0].e) || !steady(sub->cols[0].e)) return false;
    for (int i = 0; i < sub->norder; i++) {
        OrderTerm by = sub->order[i];
        if (sub->order_ref[i] >= 0) by.e = sub->cols[sub->order_ref[i]].e;
        if (!sub_local(by.e) || !steady(by.e)) return false;
        if (i) {
            g->more[g->nmore++] = by;
            continue;
        }
        const Expr *x = by.e;
        while (x->kind == EX_COLLATE) x = x->a;
        if (!g->x) g->x = x, g->xcoll = expr_collation(by.e);
        if (!xpath_same(x, g->x, 0) || expr_collation(by.e) != g->xcoll) return false;
        if (by.nulls && !g->lo.out && !g->hi.out) return false; /* (NULLs are among them) */
        g->last = by.desc;
    }
    g->what = ONE_ROW;
    return true;
}

static SubRanges *plan(const EvalCtx *ctx, const Expr *e) {
    Select *sub = e->sub;
    SubRanges *g = arena_alloc(ctx->arena, sizeof *g);
    int n = 0;
    if (sub->compound || sub->next || sub->nfrom < 1 || sub->ngroup || sub->having || sub->nwin || sub->offset || sub->nctes || !sub->where || sub->outer_aggs || sub->no_memo || !sub_from_alone(sub)) return g;
    if (!terms(g, ctx->arena, sub->where, &n) || (!g->nkey && !g->x)) return g;
    if (e->kind == EX_EXISTS) {
        for (int i = 0; i < sub->ncols; i++) {
            if (!sub->cols[i].e || has_aggregate(sub->cols[i].e)) return g; /* (one row whatever WHERE says) */
        }
        if (sub->limit && !one(sub->limit)) return g;
        g->what = ANY_ROW;
        g->ends = g->x && !(g->lo.out && g->hi.out);
    } else {
        if (sub->ncols != 1 || !sub->cols[0].e || sub->cols[0].e->kind == EX_STAR) return g;
        if (has_aggregate(sub->cols[0].e)) {
            if (sub->limit || !calls_of(g, sub->cols[0].e)) return g;
            g->what = AGGREGATES;
            g->parts = g->ne.out || (g->lo.out && g->hi.out);
            for (int i = 0; i < g->ncall && g->parts; i++) {
                if (g->kind[i] == AGG_MIN || g->kind[i] == AGG_MAX) return g;
            }
        } else if (g->ne.out || !one_row(g, sub)) {
            return g;
        }
    }
    size_t rows = 0;
    bool cold = false;
    for (int i = 0; i < sub->nfrom; i++) {
        const Table *t = sub_table(ctx, sub, i);
        if (sub->from[i].on && !sub_local(sub->from[i].on)) return g;
        if (!t && sub->nfrom > 1) return g;
        rows += !t ? ROWS_FROM(4096) : table_cold(t) ? t->root_rows : t->rows.len;
        cold = cold || (t && table_cold(t));
    }
    if (rows < ROWS_FROM(32) || rows > MOST_ROWS) return g;
    g->worth = rows < 32 ? 0 : (int64_t)rows * (cold ? 200 : 120);
    g->state = WAITING;
    return g;
}

/* ---- the sums ---- */

/* The greatest g for which the finite real r is a multiple of 2^g. */
static int grid_of(double r) {
    uint64_t b;
    memcpy(&b, &r, sizeof b);
    const int e = (int)(b >> 52 & 2047);
    const uint64_t m = (b & ((1ull << 52) - 1)) | (e ? 1ull << 52 : 0);
    return m ? (e ? e : 1) - 1075 + __builtin_ctzll(m) : INT32_MAX;
}

static void sum_add(Running *r, double v) {
    const double s = r->hi + v, b = s - r->hi, e = (r->hi - (s - b)) + (v - b) + r->lo, t = s + e, c = t - s;
    r->hi = t;
    r->lo = (s - (t - c)) + (e - c);
    r->size += fabs(v);
    const int g = grid_of(v);
    if (g < r->grid) r->grid = g;
}

static void step(Running *r, AggKind kind, Value v) {
    if (kind == AGG_COUNT_STAR) {
        r->n++;
        return;
    }
    if (v.type == VT_NULL) return;
    if (kind == AGG_MIN || kind == AGG_MAX) {
        const int c = r->n ? value_compare(v, r->best) : 0;
        if (r->n && !c && v.type != r->best.type) r->lost = true; /* (1 or 1.0: the first read) */
        if (!r->n || (kind == AGG_MIN ? c < 0 : c > 0)) r->best = v, r->lost = false;
    } else if (kind != AGG_COUNT) {
        if (v.type == VT_INT) {
            sum_add(r, (double)v.u.i);
            if (v.u.i > 1ll << 53 || v.u.i < -(1ll << 53) || r->size >= 0x1p62) r->lost = true;
            else r->sum += v.u.i;
        } else if (v.type == VT_REAL && isfinite(v.u.r)) {
            r->reals = true;
            sum_add(r, v.u.r);
        } else {
            r->lost = true;
        }
    }
    r->n++;
}

/* Has the sum of reals the same last digit, in whatever order SQLite adds
 * them? Its sum is compensated: before it is rounded it is off by less than
 * n² 2^-106 of the size. (Or nothing is ever rounded.) */
static bool sure(const Running *r) {
    if (!isfinite(r->size)) return false;
    if (r->grid == INT32_MAX || r->size <= ldexp(1, r->grid + 53)) return true;
    const double off = 4.0 * (double)r->n * (double)r->n * 0x1p-106 * r->size;
    const double room = r->lo < 0 ? (r->hi - nextafter(r->hi, -INFINITY)) / 2 + r->lo : (nextafter(r->hi, INFINITY) - r->hi) / 2 - r->lo;
    return room > off;
}

/* What the call says of the rows; false: not to be said. */
static bool said(const Running *r, AggKind kind, Value *v) {
    switch (kind) {
    case AGG_COUNT:
    case AGG_COUNT_STAR: *v = v_int(r->n); return true;
    case AGG_MIN:
    case AGG_MAX: *v = r->n ? r->best : v_null(); return !r->lost;
    default: break;
    }
    if (r->lost || (r->reals && !sure(r))) return false;
    const double all = r->reals ? r->hi : (double)r->sum;
    if (kind == AGG_TOTAL) *v = v_result(all);
    else if (!r->n) *v = v_null();
    else if (kind == AGG_AVG) *v = v_result(all / (double)r->n);
    else *v = r->reals ? v_result(all) : v_int(r->sum);
    return true;
}

/* ---- the rows ---- */

static bool begin(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static bool converted(const Link *l, Value v) {
    return (l->converts & XV_TEXTS && v.type == VT_TEXT) || (l->converts & XV_NUMBERS && (v.type == VT_INT || v.type == VT_REAL));
}

static bool add_row(RowSink *k, const Value *v) {
    SubRanges *g = k->ud;
    Value key[LINKS];
    for (int i = 0; i < g->nkey; i++) {
        if (v[i].type == VT_NULL) return true; /* (equal to nothing) */
        if (converted(&g->key[i], v[i])) return false;
        key[i] = value_coll_key(g->a, v[i], g->key[i].coll);
    }
    Value x = v_null();
    if (g->x) {
        x = v[g->nkey];
        const bool bounded = g->lo.out || g->hi.out || g->ne.out;
        if (bounded && x.type == VT_NULL) return true;
        if ((g->lo.out && converted(&g->lo, x)) || (g->hi.out && converted(&g->hi, x)) || (g->ne.out && converted(&g->ne, x))) return false;
        x = value_coll_key(g->a, x, g->xcoll);
    }
    bool fresh = !g->heap.keys.len;
    const size_t at = g->nkey ? keymap_add(&g->heap.keys, key, g->nkey, &fresh) : 0;
    if (g->ends || (g->what == ANY_ROW && !g->x)) {
        if (at * 2 == g->row.len) {
            vec_push(&g->row, x);
            vec_push(&g->row, x);
        } else if (g->ends) {
            Value *end = &g->row.items[at * 2];
            if (value_compare(x, end[0]) < 0) end[0] = x;
            if (value_compare(x, end[1]) > 0) end[1] = x;
        }
        return true;
    }
    vec_push(&g->of, (uint32_t)at);
    vec_push(&g->row, x);
    for (int i = 1; i < g->width; i++) vec_push(&g->row, v[g->nkey + (g->x != NULL) + i - 1]);
    return true;
}

static const Value *row_at(const void *ud, uint32_t at) {
    const SubRanges *g = ud;
    return &g->row.items[(size_t)at * (size_t)g->width];
}

/* The rows of each key one after another, sorted by x: pos; the key's
 * first place in from (one more at the end). */
static void in_order(const SubRanges *g, size_t nkeys, uint32_t *pos, size_t *from) {
    const size_t n = g->of.len;
    KeyAt *a = arena_alloc_raw(g->a, sizeof *a * (n + 1));
    for (size_t i = 0; i < n; i++) a[i] = (KeyAt){0, (uint32_t)i};
    if (g->x) key_sort(&(KeySort){.vals = row_at, .ud = g, .n = 1}, a, n, false);
    memset(from, 0, sizeof *from * (nkeys + 2));
    for (size_t i = 0; i < n; i++) from[g->of.items[i] + 2]++;
    for (size_t k = 2; k <= nkeys + 1; k++) from[k] += from[k - 1];
    for (size_t i = 0; i < n; i++) pos[from[g->of.items[a[i].at] + 1]++] = a[i].at;
}

static bool same_value(Value a, Value b) {
    if (a.type != b.type) return false;
    if (a.type == VT_NULL) return true;
    if (a.type == VT_INT || a.type == VT_REAL) return a.u.i == b.u.i;
    return a.n == b.n && memcmp(a.u.s, b.u.s, a.n) == 0;
}

/* The rows pos[0..n) with one value of x are entry e. */
static void entry(SubRanges *g, const uint32_t *pos, size_t n, size_t e, Running *run) {
    g->xs[e] = row_at(g, pos[0])[0];
    if (g->what == ONE_ROW) {
        const SortSpec sp = {g->more, g->nmore}; /* (the terms behind x) */
        const Value *best = row_at(g, pos[0]);
        bool lost = false;
        for (size_t i = 1; i < n; i++) {
            const Value *r = row_at(g, pos[i]);
            const int c = compare_keys(&sp, r + 2, best + 2);
            if (c < 0) best = r, lost = false;
            else if (!c && !same_value(r[1], best[1])) lost = true;
        }
        g->vals[e] = best[1];
        g->lost[e] = lost;
        return;
    }
    bool lost = false;
    for (int c = 0; c < g->ncall; c++) {
        for (size_t i = 0; i < n; i++) step(&run[c], g->kind[c], row_at(g, pos[i])[1 + c]);
        if (g->parts) {
            lost |= run[c].reals || run[c].lost;
            g->cum[(e * (size_t)g->ncall + (size_t)c) * 2] = run[c].n;
            g->cum[(e * (size_t)g->ncall + (size_t)c) * 2 + 1] = run[c].sum;
        } else {
            lost |= !said(&run[c], g->kind[c], &g->vals[e * (size_t)g->ncall + (size_t)c]);
        }
    }
    g->lost[e] = lost;
}

static void clear(const SubRanges *g, Running *run) {
    for (int c = 0; c < g->ncall; c++) run[c] = (Running){.grid = INT32_MAX};
}

/* The entries of all keys, from the rows. */
static void entries(SubRanges *g) {
    Arena *a = g->a;
    const size_t nkeys = g->nkeys = g->nkey ? g->heap.keys.len : g->row.len > 0, n = g->of.len;
    if (g->ends || (g->what == ANY_ROW && !g->x)) {
        g->start = arena_alloc_raw(a, sizeof *g->start * (nkeys + 1));
        for (size_t k = 0; k <= nkeys; k++) g->start[k] = 2 * k;
        g->xs = arena_alloc_raw(a, sizeof *g->xs * (g->row.len + 1));
        if (g->row.len) memcpy(g->xs, g->row.items, sizeof *g->xs * g->row.len);
        return;
    }
    uint32_t *pos = arena_alloc_raw(a, sizeof *pos * (n + 1));
    size_t *from = arena_alloc_raw(a, sizeof *from * (nkeys + 2));
    in_order(g, nkeys, pos, from);
    const size_t each = g->what == ANY_ROW ? 0 : g->what == ONE_ROW ? 1 : (size_t)g->ncall;
    g->start = arena_alloc_raw(a, sizeof *g->start * (nkeys + 1));
    g->xs = arena_alloc_raw(a, sizeof *g->xs * (n + 1));
    if (g->parts) g->cum = arena_alloc_raw(a, sizeof *g->cum * 2 * (n * each + 1));
    else g->vals = arena_alloc_raw(a, sizeof *g->vals * (n * each + 1));
    g->lost = arena_alloc(a, n + 1);
    const bool down = g->lo.out && !g->hi.out && g->what == AGGREGATES; /* (all from an x on) */
    uint32_t *ends = arena_alloc_raw(a, sizeof *ends * (n + 1)); /* of the entries' rows, for one key */
    Running run[CALLS];
    size_t e = 0;
    for (size_t k = 0; k < nkeys; k++) {
        g->start[k] = e;
        size_t m = 0;
        for (size_t i = from[k]; i < from[k + 1]; i++) {
            if (i > from[k] && value_compare(row_at(g, pos[i])[0], row_at(g, pos[i - 1])[0]) == 0) m--;
            ends[m++] = (uint32_t)(i + 1);
        }
        clear(g, run);
        for (size_t j = 0; j < m; j++) {
            const size_t at = down ? m - 1 - j : j, lo = at ? ends[at - 1] : from[k];
            entry(g, pos + lo, ends[at] - lo, e + at, run);
        }
        e += m;
    }
    g->start[nkeys] = e;
}

static void run_all(EvalCtx *ctx, const Select *sub, SubRanges *g) {
    Db *db = ctx->db;
    Arena *a = ctx->arena;
    Select *d = sub_without_key(ctx, sub, &(SubKey){.rest = g->rest});
    d->limit = NULL;
    d->any_order = g->what != AGGREGATES && g->what != ONE_ROW;
    const int most = g->nkey + 2 + CALLS;
    d->cols = arena_alloc(a, sizeof *d->cols * (size_t)most);
    d->ncols = 0;
    for (int i = 0; i < g->nkey; i++) d->cols[d->ncols++] = (ResultCol){(Expr *)g->key[i].own, NULL, "k"};
    if (g->x) d->cols[d->ncols++] = (ResultCol){(Expr *)g->x, NULL, "x"};
    g->width = 1;
    Expr *null = arena_alloc(a, sizeof *null);
    *null = (Expr){.kind = EX_LITERAL, .lit = v_null(), .off = sub->where->off};
    for (int i = 0; i < g->ncall; i++, g->width++) d->cols[d->ncols++] = (ResultCol){g->kind[i] == AGG_COUNT_STAR ? null : g->call[i]->args[0], NULL, "v"};
    if (g->what == ONE_ROW) {
        d->cols[d->ncols++] = (ResultCol){sub->cols[0].e, NULL, "v"};
        for (int i = 0; i < g->nmore; i++) d->cols[d->ncols++] = (ResultCol){g->more[i].e, NULL, "o"};
        g->width += 1 + g->nmore;
    }
    if (!g->tried) vec_push(&db->sub_groups, &g->heap);
    g->tried = true;
    keymap_free(&g->heap.keys);
    keymap_init(&g->heap.keys);
    g->heap.results.len = 0;
    g->a = a;
    int64_t again;
    DbError scratch = {0};
    RowSink sink = {.begin = begin, .row = add_row, .ud = g, .err = &scratch};
    const uint64_t colds = db->cold_uses;
    bool ok = sub_run_all(ctx, d, &sink, sub->xspent, &again);
    if (ok) {
        sub_release(ctx, colds, g->row.items, g->row.len);
        entries(g);
        Running run[CALLS];
        clear(g, run);
        for (int c = 0; c < g->ncall; c++) ok &= said(&run[c], g->kind[c], &g->none[c]);
    }
    vec_free(&g->of);
    vec_free(&g->row);
    if (again) g->worth = again;
    g->state = ok ? DONE : again ? WAITING : NEVER;
}

/* ---- looking up ---- */

/* The value of l's other side for this row; false: an error, which the
 * subquery reports. */
static bool other_side(EvalCtx *ctx, const Link *l, Value *v) {
    if (!narrow_converted(ctx, l->out, l->aff, v)) return false;
    if (l->coll) *v = value_coll_key(ctx->arena, *v, l->coll);
    return true;
}

/* The first of the entries [lo, hi) whose x is not below v (after: above). */
static size_t place(const SubRanges *g, size_t lo, size_t hi, const Value *v, bool after) {
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        const int c = value_compare(g->xs[mid], *v);
        if (c < 0 || (after && !c)) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* The entries asked for by this row; false: the subquery has to run. */
static bool asked(EvalCtx *ctx, SubRanges *g, Span *s) {
    Value key[LINKS], v;
    bool null = false;
    *s = (Span){0};
    for (int i = 0; i < g->nkey; i++) {
        if (!other_side(ctx, &g->key[i], &key[i])) return false;
        null |= key[i].type == VT_NULL;
    }
    const size_t k = null ? SIZE_MAX : g->nkey ? keymap_find(&g->heap.keys, key, g->nkey) : 0;
    size_t lo = 0, hi = 0;
    if (k < g->nkeys) lo = s->base = g->start[k], hi = g->start[k + 1];
    if (g->lo.out) {
        if (!other_side(ctx, &g->lo, &v)) return false;
        lo = v.type == VT_NULL ? hi : place(g, lo, hi, &v, g->lo_strict);
    }
    if (g->hi.out) {
        if (!other_side(ctx, &g->hi, &v)) return false;
        hi = v.type == VT_NULL ? lo : place(g, lo, hi, &v, !g->hi_strict);
    }
    if (g->ne.out) {
        if (!other_side(ctx, &g->ne, &v)) return false;
        if (v.type == VT_NULL) hi = lo;
        s->but = place(g, lo, hi, &v, false);
        s->but_to = place(g, s->but, hi, &v, true);
    }
    s->from = lo;
    s->to = hi;
    return true;
}

/* The sum over the entries [from, to) of what cum counts up to each. */
static int64_t between(const SubRanges *g, const Span *s, size_t from, size_t to, size_t i) {
    const size_t each = (size_t)g->ncall * 2;
    return from >= to ? 0 : g->cum[(to - 1) * each + i] - (from == s->base ? 0 : g->cum[(from - 1) * each + i]);
}

/* The calls' values for the rows of s, which has some. */
static bool aggregated(const SubRanges *g, const Span *s, Value *v) {
    if (!g->parts) {
        const size_t e = g->lo.out ? s->from : s->to - 1;
        memcpy(v, &g->vals[e * (size_t)g->ncall], sizeof *v * (size_t)g->ncall);
        return !g->lost[e];
    }
    if (g->lost[s->to - 1]) return false;
    for (size_t c = 0; c < (size_t)g->ncall; c++) {
        Running r = {.grid = INT32_MAX};
        r.n = between(g, s, s->from, s->to, 2 * c) - between(g, s, s->but, s->but_to, 2 * c);
        r.sum = between(g, s, s->from, s->to, 2 * c + 1) - between(g, s, s->but, s->but_to, 2 * c + 1);
        said(&r, g->kind[c], &v[c]);
    }
    return true;
}

bool sub_ranges_wait(const Select *sub) { return sub->ranges && sub->ranges->state == WAITING; }

bool sub_ranges_find(EvalCtx *ctx, const Expr *e, const Value **vals, size_t *n) {
    static const Value yes = {.type = VT_INT, .u.i = 1};
    Select *sub = e->sub;
    const Db *db = ctx->db;
    if (!sub->correlated || !db->memo || db->dry || db->plan) return false;
    SubRanges *g = sub->ranges;
    if (!g) g = sub->ranges = plan(ctx, e);
    if (g->state == NEVER) return false;
    if (g->state == WAITING) {
        if (sub->xspent < g->worth) return false;
        run_all(ctx, sub, g);
        if (g->state != DONE) return false;
    }
    Span s;
    if (!asked(ctx, g, &s)) return false;
    const bool some = s.to - s.from > s.but_to - s.but;
    *vals = &yes;
    *n = some;
    if (g->what == ANY_ROW) return true;
    if (g->what == ONE_ROW) {
        const size_t at = g->last ? s.to - 1 : s.from;
        if (some) *vals = &g->vals[at];
        return !some || !g->lost[at];
    }
    Value v[CALLS];
    if (!some) memcpy(v, g->none, sizeof v);
    else if (!aggregated(g, &s, v)) return false;
    if (sub->cols[0].e == g->call[0]) {
        g->out = v[0];
    } else {
        EvalCtx in = *ctx;
        in.agg_vals = v;
        if (!eval_quiet(&in, sub->cols[0].e, &g->out)) return false;
    }
    *vals = &g->out;
    *n = 1;
    return true;
}
