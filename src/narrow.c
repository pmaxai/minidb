/* One-table scans: which rows can pass WHERE (or be among the first k)
 * without looking at all of them: a rowid, indexes (ixpick.c), keyword
 * postings, column copies (scan_narrow, exec_int.h); and what WHERE needs
 * of a table that is still in its file. */
#include "colset.h"
#include "cold.h"
#include "narrow_int.h"
#include "xvals.h"
#include "colcache.h"
#include "functions.h"
#include "vcache.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* The integer a `rowid = constant` term of an AND chain compares with
 * (also a correlated subquery's `rowid = outer.col`: fixed per run). */
static bool rowid_term(const Expr *w, const Table *t, EvalCtx *ctx, int64_t *key) {
    if (!w || w->kind != EX_BINARY) return false;
    if (w->op == OP_AND) return rowid_term(w->a, t, ctx, key) || rowid_term(w->b, t, ctx, key);
    if (w->op != OP_EQ) return false;
    const Expr *col = w->a, *k = w->b;
    if (col->kind != EX_COLUMN) {
        col = w->b;
        k = w->a;
    }
    if (col->kind != EX_COLUMN || col->depth != 0 || !(col->col == -1 || col->col == t->ipk) || !narrow_fixed(k)) {
        return false;
    }
    Value v;
    const bool ok = eval_quiet(ctx, k, &v);
    if (ok && (v.type == VT_TEXT || v.type == VT_REAL)) v = apply_affinity(ctx->arena, v, AFF_NUMERIC); /* ('5', 5.0) */
    if (!ok || v.type != VT_INT) return false;
    *key = v.u.i;
    return true;
}

static bool numeric_aff(int a) {
    return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL;
}

bool narrow_sub_fixed(const Select *q) {
    if (!q->ran) return false; /* (bound: it says what it reads) */
    if (!q->correlated) return true;
    if (q->no_memo || !q->nouter) return false;
    for (int i = 0; i < q->nouter; i++) {
        if (q->outer[i]->depth <= 0) return false;
    }
    return true;
}

bool narrow_fixed(const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN) return e->depth > 0;
    if (e->kind == EX_SUBQUERY && !e->rown && !e->sub->no_memo && narrow_sub_fixed(e->sub)) return true;
    if (e->sub || e->kind == EX_EXISTS || e->win || e->kind == EX_STAR) return false;
    if (e->kind == EX_FUNC && !e->fdef) return false;
    if (e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return false;
    if (!narrow_fixed(e->a) || !narrow_fixed(e->b) || !narrow_fixed(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!narrow_fixed(e->args[i])) return false;
    }
    return true;
}

int narrow_converts(const Expr *k, int aff) {
    const int kaff = expr_affinity_of(k);
    return numeric_aff(kaff) && !numeric_aff(aff) ? XV_TEXTS : aff == -1 && kaff == AFF_TEXT ? XV_NUMBERS : 0;
}

bool narrow_value(EvalCtx *ctx, const Expr *k, int aff, Value *v) { return !narrow_converts(k, aff) && narrow_converted(ctx, k, aff, v); }

bool narrow_converted(EvalCtx *ctx, const Expr *k, int aff, Value *v) {
    const int kaff = expr_affinity_of(k);
    if (!eval_quiet(ctx, k, v)) return false;
    if (numeric_aff(aff) != numeric_aff(kaff)) *v = apply_affinity(ctx->arena, *v, AFF_NUMERIC);
    else if ((aff == AFF_TEXT && kaff == -1) || (aff == -1 && kaff == AFF_TEXT)) *v = apply_affinity(ctx->arena, *v, AFF_TEXT); /* (not for a column without a type) */
    return true;
}

/* A range term on the rowid (col -1) or an indexed column: bounds with
 * the constants converted as the comparisons convert them. */
typedef struct {
    int col;
    const Value *lo, *hi; /* NULL = no bound */
    bool lo_strict, hi_strict;
    Value lov, hiv;
} RangeTerm;

static bool range_col(const Expr *c, const Table *t, int *col) {
    if (c->kind != EX_COLUMN || c->depth != 0) return false;
    if (c->col == -1 || c->col == t->ipk) *col = -1;
    else if (c->col >= 0 && colidx_of(t, c->col)) *col = c->col;
    else return false;
    return true;
}

static bool range_value(const Expr *c, int col, const Expr *k, EvalCtx *ctx, Value *v) {
    return k->konst && narrow_value(ctx, k, col < 0 ? AFF_INTEGER : c->aff, v);
}

static bool range_term(const Expr *w, const Table *t, EvalCtx *ctx, RangeTerm *r) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return range_term(w->a, t, ctx, r) || range_term(w->b, t, ctx, r);
    memset(r, 0, sizeof *r);
    if ((w->kind == EX_BETWEEN || w->kind == EX_BINARY) && w->coll) return false; /* (BINARY index order) */
    if (w->kind == EX_BETWEEN) {
        if (w->negated || !range_col(w->a, t, &r->col) || !range_value(w->a, r->col, w->b, ctx, &r->lov) ||
            !range_value(w->a, r->col, w->c, ctx, &r->hiv)) {
            return false;
        }
        r->lo = &r->lov;
        r->hi = &r->hiv;
        return true;
    }
    if (w->kind != EX_BINARY || w->op < OP_LT || w->op > OP_GE) return false;
    OpKind op = w->op;
    const Expr *c = w->a, *k = w->b;
    if (!range_col(c, t, &r->col)) { /* constant op column: flip */
        c = w->b;
        k = w->a;
        op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : OP_LE;
        if (!range_col(c, t, &r->col)) return false;
    }
    bool upper = op == OP_LT || op == OP_LE;
    if (!range_value(c, r->col, k, ctx, upper ? &r->hiv : &r->lov)) return false;
    if (upper) r->hi = &r->hiv, r->hi_strict = op == OP_LT;
    else r->lo = &r->lov, r->lo_strict = op == OP_GT;
    return true;
}

/* A number for a column with numeric affinity, a text for one with TEXT
 * affinity (its other values, blobs, are greater than any text in both):
 * NULL comes first in an index (value_compare), then the numbers, then text
 * and blobs, which are greater than any number for SQL, too. */
bool narrow_plain_bound(const Value *v, int aff) {
    if (!v) return true;
    return numeric_aff(aff) ? v->type == VT_INT || (v->type == VT_REAL && v->u.r == v->u.r) : aff == AFF_TEXT && v->type == VT_TEXT;
}

static bool plain_number(const Value *v) { return !v || v->type == VT_INT || (v->type == VT_REAL && v->u.r == v->u.r); }

int narrow_terms(const Expr *w, const Expr **out, int n) {
    if (!w || n == AND_TERMS) return n;
    if (w->kind == EX_BINARY && w->op == OP_AND) return narrow_terms(w->b, out, narrow_terms(w->a, out, n));
    out[n] = w;
    return n + 1;
}

bool scan_index_order(Scan *sc, int col) {
    if (sc->sl->n != 1 || sc->narrowed || col < 0) return false;
    Table *t = sc->sl->src[0].t;
    if (col == t->ipk || !colidx_range(t, col, NULL, false, NULL, false, sc->ctx->arena, &sc->ix, &sc->ix_n)) return false;
    sc->ix_key = colidx_key(t, col, &sc->ix_nkey);
    sc->ix_neq = 0;
    sc->xp = NULL;
    sc->narrowed = true;
    sc->order_col = col;
    return true;
}

int64_t scan_skip(Scan *sc, int64_t n) {
    if (sc->done || sc->failed || sc->sl->n != 1 || scan_cc_any(sc) || n <= 0) return 0;
    const Table *t = sc->sl->src[0].t;
    if (t->gen || t->stream) return 0;
    const size_t end = sc->ix ? sc->ix_n : sc->reverse ? sc->rev_hi - sc->rev_lo : sc->narrowed ? sc->end : t->rows.len;
    const size_t left = end > sc->next ? end - sc->next : 0, k = (uint64_t)n < left ? (size_t)n : left;
    sc->next += k;
    return (int64_t)k;
}

/* The rows of an index of our own, from its end: SQLite has none and sorts,
 * so rows with the same key stay in the order of the scan. */
static bool own_backwards(Scan *sc) {
    const Table *t = sc->sl->src[0].t;
    if (sc->sl->n != 1 || !sc->ix || !sc->ix_key || sc->ix_nkey != 1 || sc->next || t->rows.len >= LARGE_TABLE_ROWS || colidx_of(t, sc->ix_key[0])) return false;
    const int c = sc->ix_key[0], coll = t->cols[c].coll;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof *pos * (sc->ix_n + 1));
    size_t n = 0;
    for (size_t end = sc->ix_n, from; end; end = from) {
        const Value v = t->rows.items[sc->ix[end - 1]]->vals[c];
        for (from = end - 1; from && value_compare_coll(t->rows.items[sc->ix[from - 1]]->vals[c], v, coll) == 0;) from--;
        memcpy(pos + n, sc->ix + from, sizeof *pos * (end - from));
        n += end - from;
    }
    sc->ix = pos;
    sc->ix_key = NULL;
    sc->picked = false;
    return true;
}

void scan_descend(Scan *sc, const int *cols, int n) {
    if (sc->reverse) return; /* (as SQLite walks an index: covering.c) */
    bool unique = false;
    for (int i = 0; i < n; i++) unique = unique || cols[i] == -1 || cols[i] == sc->sl->src[0].t->ipk;
    if (unique || !own_backwards(sc)) scan_reverse(sc);
}

void scan_reverse(Scan *sc) {
    if (!sc->ix) {
        sc->rev_lo = sc->narrowed ? sc->next : 0;
        sc->rev_hi = sc->narrowed ? sc->end : sc->sl->src[0].t->rows.len;
        sc->next = 0;
    }
    sc->reverse = true;
}

bool scan_sorted_by(Scan *sc, const int *cols, int n) {
    if (sc->sl->n != 1 || n < 1) return false;
    Table *t = sc->sl->src[0].t;
    int nkey = 0;
    const int *key = NULL;
    if (sc->ix) {
        if (!sc->ix_key) return false;
        key = sc->ix_key;
        nkey = sc->ix_nkey;
    } else if (!colidx_rowid_ordered(t)) {
        return false;
    }
    const int one = sc->ix ? sc->ix_neq : 0;
    for (int i = 0, j = one; i < n; i++) {
        const bool rowid = cols[i] == -1 || cols[i] == t->ipk;
        bool fixed = false; /* (has one value) */
        for (int k = 0; k < one; k++) fixed = fixed || key[k] == cols[i];
        if (fixed) continue;
        if (j < nkey ? cols[i] != key[j] : (j > nkey || !rowid)) return false;
        j++;
    }
    return true;
}

/* A `col IN (constants)` term of an AND chain on the rowid or an indexed
 * column. */
static const Expr *in_term(const Expr *w, const Table *t) {
    if (!w) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = in_term(w->a, t);
        return e ? e : in_term(w->b, t);
    }
    if (w->kind != EX_IN || w->negated || (!w->sub && w->nargs < 1) || w->coll) return NULL;
    const Expr *c = w->a;
    if (c->kind != EX_COLUMN || c->depth != 0) return NULL;
    if (!(c->col == -1 || c->col == t->ipk || (c->col >= 0 && colidx_of(t, c->col)))) return NULL;
    for (int i = 0; i < w->nargs; i++)
        if (!w->args[i]->konst) return NULL;
    return w;
}

/* (each: a subquery that depends on the row runs for the current one.)
 * The values of the IN term w on a column of affinity caff, as the
 * comparison converts them, NULLs left out: a list's take the column's
 * affinity (they have none); a subquery (not one that depends on the row:
 * a dry run binds it first, as check_unrun) runs once for the statement,
 * or for the enclosing query's row, and its column's affinity counts too (eval.c compare_affinity). False
 * when the comparison would convert the column's side, the values are not
 * to be had now (the WHERE reports errors), or a subquery gives more than
 * max of them (lookups would cost more than a scan). */
bool narrow_in_values(EvalCtx *ctx, const Expr *w, int caff, size_t max, bool each, Value **vals, int *n) {
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    const Value *src = NULL;
    size_t m = (size_t)w->nargs;
    int fb = -1; /* the other side's affinity (VALUES: none) */
    bool ok = true;
    if (w->sub) {
        Select *sub = w->sub;
        ok = !colset_over(ctx, w, max) && ctx->subquery && (sub->ran || check_unrun(ctx, (Expr *)w)) && (each || narrow_sub_fixed(sub)) &&
             ctx->subquery(ctx, w, 0, &src, &m) && m <= max && m < INT32_MAX;
        const Expr *r0 = ok ? sub->res0 : NULL;
        if (r0 && r0->kind == EX_SUBQUERY) ok = false; /* (its affinity is another query's) */
        if (ok && in_select_coll(w) != COLL_BINARY) ok = false; /* (the index is in BINARY order) */
        fb = r0 ? expr_affinity_of(r0) : -1;
    }
    Value *vk = ok ? arena_alloc(ctx->arena, (m + 1) * sizeof *vk) : NULL;
    int o = 0;
    for (size_t i = 0; ok && i < m; i++) {
        Value v;
        if (src) v = src[i];
        else if (!eval_expr(ctx, w->args[i], &v)) ok = false;
        if (!ok || v.type == VT_NULL) continue; /* (NULL matches nothing) */
        if (numeric_aff(caff) && !numeric_aff(fb)) v = apply_affinity(ctx->arena, v, AFF_NUMERIC);
        else if (caff == AFF_TEXT && fb == -1) v = apply_affinity(ctx->arena, v, AFF_TEXT);
        vk[o++] = v;
    }
    ctx->err = saved;
    if (!ok || (numeric_aff(fb) && !numeric_aff(caff)) || (caff == -1 && fb == AFF_TEXT)) return false; /* (the column's side would become a number, or a text) */
    *vals = vk;
    *n = o;
    return true;
}

size_t narrow_set(EvalCtx *ctx, const Expr *w, const Value **vals) {
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    size_t m = 0;
    const bool ok = ctx->subquery && (w->sub->ran || check_unrun(ctx, (Expr *)w)) && narrow_sub_fixed(w->sub) && ctx->subquery(ctx, w, 0, vals, &m);
    ctx->err = saved;
    return ok ? m : 0;
}

bool narrow_in_list(EvalCtx *ctx, const Expr *w, int caff, size_t max, Value **vals, int *n) { return narrow_in_values(ctx, w, caff, max, false, vals, n); }

bool narrow_rowids(EvalCtx *ctx, const Expr *w, size_t max, int64_t **ids, int *n) {
    Value *vals;
    int nv;
    if (!narrow_in_list(ctx, w, AFF_INTEGER, max, &vals, &nv)) return false;
    int64_t *ik = arena_alloc_raw(ctx->arena, ((size_t)nv + 1) * sizeof *ik);
    int m = 0;
    for (int i = 0; i < nv; i++) {
        Value v = apply_affinity(ctx->arena, vals[i], AFF_NUMERIC); /* (3.0 is rowid 3) */
        if (v.type == VT_INT) ik[m++] = v.u.i; /* (2.5, 1e300, 'x', x'00' equal no rowid) */
    }
    ints_sort(ik, (size_t)m);
    int o = 0;
    for (int i = 0; i < m; i++) {
        if (!o || ik[i] != ik[o - 1]) ik[o++] = ik[i];
    }
    *ids = ik;
    *n = o;
    return true;
}

size_t narrow_lookups_max(const Table *t) {
    /* (a stand-in's table in the file; a commit writes root_rows of others) */
    const uint64_t rows = t->origin && t->root_rows > t->rows.len ? t->root_rows : t->rows.len;
    return (size_t)(rows / 8 + 64);
}

/* The smallest integer not below bound v (above it if strict) into *lo;
 * false when there is none. */
static bool int_from(const Value *v, bool strict, int64_t *lo) {
    if (v->type == VT_INT) {
        if (strict && v->u.i == INT64_MAX) return false;
        *lo = v->u.i + strict;
        return true;
    }
    double c = ceil(v->u.r);
    if (c >= 9223372036854775808.0) return false;
    *lo = c < -9223372036854775808.0 ? INT64_MIN : (int64_t)c + (strict && c == v->u.r);
    return true;
}

static bool int_upto(const Value *v, bool strict, int64_t *hi) {
    if (v->type == VT_INT) {
        if (strict && v->u.i == INT64_MIN) return false;
        *hi = v->u.i - strict;
        return true;
    }
    double f = floor(v->u.r);
    if (f < -9223372036854775808.0) return false;
    *hi = f >= 9223372036854775808.0 ? INT64_MAX : (int64_t)f - (strict && f == v->u.r);
    return true;
}

/* Does w want NULL in a column that has none (WHERE id IS NULL)? */
static bool never_null(const Expr *w, const Table *t) {
    if (w->kind != EX_BINARY || w->op != OP_IS || w->rown || w->b->kind != EX_LITERAL || w->b->bound || w->b->lit.type != VT_NULL) return false;
    const Expr *e = w->a;
    return e->kind == EX_COLUMN && !e->depth && (e->col == -1 || e->col == t->ipk || (e->col < t->ncols && t->cols[e->col].not_null));
}

static bool rowid_bounds(EvalCtx *ctx, Table *t, const Expr *w, int64_t *lo, int64_t *hi) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        bool a = rowid_bounds(ctx, t, w->a, lo, hi), b = rowid_bounds(ctx, t, w->b, lo, hi);
        return a || b;
    }
    int64_t l = INT64_MIN, h = INT64_MAX;
    RangeTerm r;
    if (rowid_term(w, t, ctx, &l)) {
        h = l;
    } else if (never_null(w, t)) {
        l = 1, h = 0;
    } else {
        if (!range_term(w, t, ctx, &r) || r.col >= 0) return false;
        bool null = (r.lo && r.lo->type == VT_NULL) || (r.hi && r.hi->type == VT_NULL);
        if (!null && (!plain_number(r.lo) || !plain_number(r.hi))) return false;
        if (null || (r.lo && !int_from(r.lo, r.lo_strict, &l)) || (r.hi && !int_upto(r.hi, r.hi_strict, &h))) l = 1, h = 0;
    }
    if (l > *lo) *lo = l;
    if (h < *hi) *hi = h;
    if (l > h) *lo = 1, *hi = 0; /* no rowid at all */
    return true;
}

bool scan_rowid_bounds(Scan *sc, Table *t, const Expr *where, int64_t *lo, int64_t *hi) {
    *lo = INT64_MIN;
    *hi = INT64_MAX;
    return rowid_bounds(sc->ctx, t, where, lo, hi);
}

bool scan_rowids_alone(const Table *t, const Expr *w) {
    if (w && w->kind == EX_BINARY && w->op == OP_AND) return scan_rowids_alone(t, w->a) && scan_rowids_alone(t, w->b);
    const Expr *of[3] = {w ? w->a : NULL, w ? w->b : NULL, w && w->kind == EX_BETWEEN ? w->c : NULL};
    if (!w || w->negated || w->rown || (w->kind != EX_BETWEEN && !(w->kind == EX_BINARY && w->op >= OP_LT && w->op <= OP_GE))) return false;
    int bounds = 0;
    for (int i = 0; i < 3; i++) {
        if (of[i] && of[i]->kind == EX_LITERAL && of[i]->lit.type == VT_INT) bounds++;
        else if (of[i] && !(of[i]->kind == EX_COLUMN && !of[i]->depth && (of[i]->col == -1 || of[i]->col == t->ipk) && (!i || w->kind == EX_BINARY))) return false;
    }
    return bounds == (w->kind == EX_BETWEEN ? 2 : 1);
}

static const Expr *rowid_in_term(const Expr *w, const Table *t) {
    if (w && w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = rowid_in_term(w->a, t);
        return e ? e : rowid_in_term(w->b, t);
    }
    const Expr *e = in_term(w, t);
    return e && (e->a->col == -1 || e->a->col == t->ipk) ? e : NULL;
}

bool scan_rowid_list(Scan *sc, Table *t, const Expr *where, bool subs, const int64_t **ids, int *n) {
    const Expr *w = rowid_in_term(where, t);
    int64_t *ik;
    if (!w || (w->sub && !subs) || !narrow_rowids(sc->ctx, w, narrow_lookups_max(t), &ik, n)) return false;
    *ids = ik;
    return true;
}

bool reads_no_row(const SourceList *sl, const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN) return e->depth > 0;
    if (e->win || e->agg_out || e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return false;
    if (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet)) return false;
    if (e->sub && (!sl || access_reads(sl, e))) return false; /* (UINT32_MAX: not known) */
    if (!reads_no_row(sl, e->a) || !reads_no_row(sl, e->b) || !reads_no_row(sl, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!reads_no_row(sl, e->args[i])) return false;
    }
    return true;
}

bool expr_fixed(const Expr *e) { return e->konst || reads_no_row(NULL, e); }

static bool has_sub(const Expr *e) {
    if (!e) return false;
    if (e->sub || has_sub(e->a) || has_sub(e->b) || has_sub(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_sub(e->args[i])) return true;
    }
    return false;
}

/* Conditions that read no row are tested once, before any row is looked
 * for: one that is not true leaves nothing to scan. Those without
 * subqueries as in SQLite; the others SQLite tests with the first row, so
 * an error in one is left to that. */
static bool fixed_terms_hold(Scan *sc, const Expr *where) {
    EvalCtx *ctx = sc->ctx;
    const Db *db = ctx->db;
    if (!where || !db || db->dry || db->plan || (ctx->sel && ctx->sel->by_row && where == ctx->sel->where)) return true;
    const Expr *w[AND_TERMS];
    const int n = narrow_terms(where, w, 0);
    bool none = n < AND_TERMS;
    for (int i = 0; i < n; i++) {
        bool yes;
        const bool sub = has_sub(w[i]);
        if (sub && !check_unrun(ctx, (Expr *)w[i])) { /* (bound first: it says what it reads) */
            sc->failed = true;
            return false;
        }
        if (!reads_no_row(sc->sl, w[i])) continue;
        none = false;
        DbError *saved = ctx->err, scratch = {0};
        if (sub) ctx->err = &scratch;
        const bool ok = eval_test(ctx, w[i], false, &yes);
        ctx->err = saved;
        if (!ok && !sub) {
            sc->failed = true;
            return false;
        }
        if (!ok || yes) continue;
        sc->done = true;
        return false;
    }
    if (none && ctx->sel && where == ctx->sel->where) ctx->sel->by_row = true;
    return true;
}

void scan_narrow(Scan *sc, const Expr *where) {
    if (sc->done || !fixed_terms_hold(sc, where)) return;
    if (!cold_fill(sc, where)) {
        sc->failed = true;
        return;
    }
    if (sc->star_left) { /* (the order of the groups is that of SQLite's loops) */
        access_plan_order(sc, where);
        return;
    }
    if (sc->sl->n > 1) {
        access_plan_order(sc, where);
        access_plan_join(sc, where);
        if (!sc->first || sc->led) { /* (else jointopk.c knows the outermost table's rows) */
            access_plan_outer(sc);
            access_plan_semi(sc, where);
        }
        early_plan(sc);
    }
    if (sc->sl->n != 1) return;
    Table *t = sc->sl->src[0].t;
    if (t->stream) return;
    int64_t key;
    if (t->fts && scan_narrow_match(sc, t, where)) return;
    if (t->rows.len == 0 || t->gen) return; /* (a recursive CTE whose rows come on demand: plain scan) */
    if (!rowid_term(where, t, sc->ctx, &key)) {
        scan_pick(sc, t, where);
        if (!sc->narrowed || (!sc->reverse && !sc->exact)) scan_vec_below(sc, where);
        if (!sc->exact) scan_cc_prepare(sc, t, where);
        return;
    }
    size_t lo = 0, hi = t->rows.len;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (t->rows.items[mid]->rowid < key) lo = mid + 1;
        else hi = mid;
    }
    bool hit = lo < t->rows.len && t->rows.items[lo]->rowid == key;
    /* a hit is the only row with that rowid even if the rows are not in
     * order; a miss proves absence only if they are */
    if (!hit && !colidx_rowid_ordered(t)) return; /* full scan */
    sc->next = lo;
    sc->end = hit ? lo + 1 : lo;
    sc->narrowed = true;
    plan_note(sc->ctx->db, "SEARCH %s USING INTEGER PRIMARY KEY (rowid=?)", sc->sl->src[0].name);
}

