/* One-table scans: which rows can pass WHERE (or be among the first k)
 * without looking at all of them: rowid and column index lookups, ranges,
 * IN lists, keyword postings, column copies (scan_narrow, exec_int.h). */
#include "cold.h"
#include "colindex.h"
#include "exec_int.h"
#include "colcache.h"
#include "vcache.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool outer_fixed(const Expr *e);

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
    if (col->kind != EX_COLUMN || col->depth != 0 || !(col->col == -1 || col->col == t->ipk) || !outer_fixed(k)) {
        return false;
    }
    Value v;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, k, &v);
    ctx->err = saved;
    if (ok && (v.type == VT_TEXT || v.type == VT_REAL)) v = apply_affinity(ctx->arena, v, AFF_NUMERIC); /* ('5', 5.0) */
    if (!ok || v.type != VT_INT) return false;
    *key = v.u.i;
    return true;
}

static bool numeric_aff(int a) {
    return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL;
}

/* An `indexed column = constant` term of an AND chain: the column, and the
 * constant converted as SQLite's comparison affinity converts it, so rows
 * match exactly when their stored value compares equal to *key. A term
 * whose comparison would convert the column's values is not used. */
/* Fixed while this query runs once: constants and the enclosing queries'
 * columns, or expressions of them (a correlated subquery's key). */
static bool outer_fixed(const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN) return e->depth > 0;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win || e->kind == EX_STAR) return false;
    if (e->kind == EX_FUNC && !e->fdef) return false;
    if (e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return false;
    if (!outer_fixed(e->a) || !outer_fixed(e->b) || !outer_fixed(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!outer_fixed(e->args[i])) return false;
    }
    return true;
}

static bool no_aff(int a) {
    return a == -1 || a == AFF_NONE; /* BLOB affinity compares as none */
}

static bool index_term(const Expr *w, Table *t, EvalCtx *ctx, int *colno, Value *key, const Expr **term) {
    if (!w || w->kind != EX_BINARY) return false;
    if (w->op == OP_AND) {
        return index_term(w->a, t, ctx, colno, key, term) || index_term(w->b, t, ctx, colno, key, term);
    }
    if (w->op != OP_EQ || w->coll) return false; /* (column indexes are in BINARY order) */
    const Expr *col = w->a, *k = w->b;
    if (col->kind != EX_COLUMN || col->depth != 0) {
        col = w->b;
        k = w->a;
    }
    if (col->kind != EX_COLUMN || col->depth != 0 || col->col < 0 || col->col == t->ipk || !outer_fixed(k)) {
        return false;
    }
    int kaff = k->kind == EX_COLUMN ? k->aff : k->kind == EX_CAST ? k->cast_aff : -1;
    if (numeric_aff(kaff) && !numeric_aff(col->aff)) return false;
    if (no_aff(col->aff) && kaff == AFF_TEXT) return false; /* the column side would become text */
    if (!colidx_covers(t, col->col)) {
        /* a correlated subquery runs once per outer row: an automatic
         * index (sorted the second time it is wanted) beats a scan each */
        if (k->konst || t->auto_index || t->rows.len < 256) return false;
        colidx_auto_add(t, col->col);
    }
    Value v;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, k, &v);
    ctx->err = saved;
    if (!ok) return false; /* WHERE reports it */
    if (numeric_aff(col->aff) && !numeric_aff(kaff)) v = apply_affinity(ctx->arena, v, AFF_NUMERIC);
    else if (col->aff == AFF_TEXT && kaff == -1) v = apply_affinity(ctx->arena, v, AFF_TEXT); /* (not for a column without a type) */
    *colno = col->col;
    *key = v;
    *term = w;
    return true;
}

/* A range term on the rowid (col -1) or an indexed column: bounds with
 * the constants converted as the comparisons convert them. */
typedef struct {
    int col;
    const Value *lo, *hi; /* NULL = no bound */
    bool lo_strict, hi_strict;
    Value lov, hiv;
    const Expr *term; /* the WHERE term it came from */
    int aff;          /* the column's affinity */
} RangeTerm;

static bool range_col(const Expr *c, const Table *t, int *col) {
    if (c->kind != EX_COLUMN || c->depth != 0) return false;
    if (c->col == -1 || c->col == t->ipk) *col = -1;
    else if (c->col >= 0 && colidx_of(t, c->col)) *col = c->col;
    else return false;
    return true;
}

static bool range_value(const Expr *c, int col, const Expr *k, EvalCtx *ctx, Value *v) {
    if (!k->konst) return false;
    int fa = col < 0 ? AFF_INTEGER : c->aff, kaff = k->kind == EX_CAST ? k->cast_aff : -1;
    if (numeric_aff(kaff) && !numeric_aff(fa)) return false;
    if (fa == -1 && kaff == AFF_TEXT) return false;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, k, v);
    ctx->err = saved;
    if (!ok) return false;
    if (numeric_aff(fa) && !numeric_aff(kaff)) *v = apply_affinity(ctx->arena, *v, AFF_NUMERIC);
    else if (fa == AFF_TEXT && kaff == -1) *v = apply_affinity(ctx->arena, *v, AFF_TEXT);
    return true;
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
        r->term = w;
        r->aff = r->col < 0 ? AFF_INTEGER : w->a->aff;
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
    r->term = w;
    r->aff = r->col < 0 ? AFF_INTEGER : c->aff;
    return true;
}

/* A bound that the column's index order compares as SQL does: a number for
 * a column with numeric affinity, a text for one with TEXT affinity (its
 * other values, blobs, are greater than any text in both). */
static bool plain_bound(const Value *v, int aff) {
    if (!v) return true;
    return numeric_aff(aff) ? v->type == VT_INT || (v->type == VT_REAL && v->u.r == v->u.r) : aff == AFF_TEXT && v->type == VT_TEXT;
}

static bool plain_number(const Value *v) { return !v || v->type == VT_INT || (v->type == VT_REAL && v->u.r == v->u.r); }

/* The range's rows are exactly WHERE's: WHERE is only terms on this one
 * column, with bounds of its kind (plain_bound). For numbers: index order
 * (value_compare) puts NULL first, then the numbers (compared as the term
 * compares them), then text and blobs, which the term finds greater than
 * any number (true for > and >=, false for < and <=): the same rows as
 * the slice. Only NULL (the term is never true) sits in a slice without
 * a lower bound, so an indexed column needs one (rowids are never NULL). */
static bool range_exact(const RangeTerm *r, bool only_terms) { return only_terms && (r->lo || r->col < 0); }

/* The other range terms of the AND chain w on r's column make r narrower.
 * True if w is only such terms, on numbers (range_exact). */
static bool range_tighten(const Expr *w, const Table *t, EvalCtx *ctx, RangeTerm *r) {
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const bool a = range_tighten(w->a, t, ctx, r), b = range_tighten(w->b, t, ctx, r);
        return a && b;
    }
    RangeTerm x;
    if (!range_term(w, t, ctx, &x) || x.col != r->col) return false;
    const int lo = !x.lo ? -1 : !r->lo ? 1 : value_compare(*x.lo, *r->lo);
    if (lo > 0 || (lo == 0 && x.lo_strict)) r->lov = *x.lo, r->lo = &r->lov, r->lo_strict = x.lo_strict;
    const int hi = !x.hi ? 1 : !r->hi ? -1 : value_compare(*x.hi, *r->hi);
    if (hi < 0 || (hi == 0 && x.hi_strict)) r->hiv = *x.hi, r->hi = &r->hiv, r->hi_strict = x.hi_strict;
    return plain_bound(x.lo, x.aff) && plain_bound(x.hi, x.aff);
}

/* EXPLAIN QUERY PLAN text of a range's bounds on column col, as SQLite
 * writes them. */
static const char *range_text(const RangeTerm *r, const char *col, Arena *a) {
    StrBuf sb = {0};
    if (r->lo) sb_printf(&sb, "%s>?", col);
    if (r->hi) sb_printf(&sb, "%s%s<?", r->lo ? " AND " : "", col);
    const char *s = arena_strndup(a, sb_cstr(&sb), sb.len);
    sb_free(&sb);
    return s;
}

enum { AND_TERMS = 16 };

/* The terms of an AND chain (the first ones). */
static int and_terms(const Expr *w, const Expr **out, int n) {
    if (!w || n == AND_TERMS) return n;
    if (w->kind == EX_BINARY && w->op == OP_AND) return and_terms(w->b, out, and_terms(w->a, out, n));
    out[n] = w;
    return n + 1;
}

/* How many rows the range holds, SIZE_MAX if that cannot be told. */
static size_t range_rows(Table *t, const RangeTerm *r, Arena *a) {
    size_t from, to;
    const uint32_t *pos;
    if (r->col < 0) return colidx_rowid_span(t, r->lo, r->lo_strict, r->hi, r->hi_strict, &from, &to) ? to - from : SIZE_MAX;
    return colidx_range(t, r->col, r->lo, r->lo_strict, r->hi, r->hi_strict, a, &pos, &to) ? to : SIZE_MAX;
}

/* The range to use if WHERE bounds several columns: one with both bounds
 * (what SQLite takes, not knowing the rows) before one with one, then the
 * one with fewer rows. */
static bool best_range(Scan *sc, Table *t, const Expr *where, RangeTerm *best, bool *only_terms) {
    const Expr *w[AND_TERMS];
    const int n = and_terms(where, w, 0);
    int found = 0;
    size_t rows = SIZE_MAX;
    int seen[AND_TERMS];
    for (int i = 0; i < n; i++) {
        RangeTerm r;
        if (!range_term(w[i], t, sc->ctx, &r)) continue;
        bool again = false;
        for (int j = 0; j < found; j++) again = again || seen[j] == r.col;
        if (again) continue;
        seen[found++] = r.col;
        const bool only = range_tighten(where, t, sc->ctx, &r);
        if (found > 1) {
            if (found == 2) rows = range_rows(t, best, sc->ctx->arena);
            const size_t m = range_rows(t, &r, sc->ctx->arena);
            const bool two = r.lo && r.hi, btwo = best->lo && best->hi;
            if (m == SIZE_MAX || (two == btwo ? m >= rows : btwo)) continue;
            rows = m;
        }
        *best = r;
        if (best->lo) best->lo = &best->lov;
        if (best->hi) best->hi = &best->hiv;
        *only_terms = only;
    }
    return found > 0;
}

static bool narrow_by_range(Scan *sc, Table *t, const Expr *where) {
    RangeTerm r;
    bool only_terms = false;
    if (!best_range(sc, t, where, &r, &only_terms)) return false;
    if (r.col < 0) {
        size_t from, to;
        if (!colidx_rowid_span(t, r.lo, r.lo_strict, r.hi, r.hi_strict, &from, &to)) return false;
        sc->next = from;
        sc->end = to;
        plan_note(sc->ctx->db, "SEARCH %s USING INTEGER PRIMARY KEY (%s)", sc->sl->src[0].name,
                  range_text(&r, "rowid", sc->ctx->arena));
    } else if (colidx_range(t, r.col, r.lo, r.lo_strict, r.hi, r.hi_strict, sc->ctx->arena, &sc->ix, &sc->ix_n)) {
        sc->ix_key = colidx_key(t, r.col, &sc->ix_nkey);
        char ix[160];
        colidx_describe(t, r.col, ix, sizeof ix);
        plan_note(sc->ctx->db, "SEARCH %s USING %s (%s)", sc->sl->src[0].name, ix,
                  range_text(&r, t->cols[r.col].name, sc->ctx->arena));
    } else {
        return false;
    }
    sc->narrowed = true;
    sc->exact = range_exact(&r, only_terms);
    return true;
}

bool scan_index_order(Scan *sc, int col) {
    if (sc->sl->n != 1 || sc->narrowed || col < 0) return false;
    Table *t = sc->sl->src[0].t;
    if (col == t->ipk || !colidx_range(t, col, NULL, false, NULL, false, sc->ctx->arena, &sc->ix, &sc->ix_n)) return false;
    sc->ix_key = colidx_key(t, col, &sc->ix_nkey);
    sc->narrowed = true;
    sc->order_col = col;
    return true;
}

int64_t scan_skip(Scan *sc, int64_t n) {
    if (sc->done || sc->failed || sc->started || sc->sl->n != 1 || sc->cc_n || n <= 0) return 0;
    const Table *t = sc->sl->src[0].t;
    if (t->gen || t->stream) return 0;
    const size_t end = sc->ix ? sc->ix_n : sc->reverse ? sc->rev_hi - sc->rev_lo : sc->narrowed ? sc->end : t->rows.len;
    const size_t left = end > sc->next ? end - sc->next : 0, k = (uint64_t)n < left ? (size_t)n : left;
    sc->next += k;
    return (int64_t)k;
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
    for (int i = 0; i < n; i++) {
        bool rowid = cols[i] == -1 || cols[i] == t->ipk;
        if (i < nkey ? cols[i] != key[i] : (i > nkey || !rowid)) return false;
    }
    return true;
}

/* col = … on a column that leads a declared index? */
static bool declared_eq(const Expr *w, const Table *t) {
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a;
        if (c->kind == EX_COLUMN && c->depth == 0 && c->col >= 0 && colidx_of(t, c->col)) return true;
    }
    return false;
}

static bool narrow_by_index(Scan *sc, Table *t, const Expr *where) {
    int col;
    Value key;
    const uint32_t *pos;
    size_t n;
    const Expr *term;
    if (!index_term(where, t, sc->ctx, &col, &key, &term) || !colidx_equal(t, col, key, sc->ctx->arena, &pos, &n)) return false;
    if (where != term && n > 16) { /* another one may have fewer rows */
        const Expr *w[AND_TERMS];
        const int nw = and_terms(where, w, 0);
        for (int i = 0; i < nw; i++) {
            const uint32_t *p;
            size_t m;
            int c;
            Value k;
            const Expr *x;
            if (w[i] == term || !declared_eq(w[i], t) || !index_term(w[i], t, sc->ctx, &c, &k, &x)) continue;
            if (colidx_equal(t, c, k, sc->ctx->arena, &p, &m) && m < n) pos = p, n = m, col = c, key = k, term = x;
        }
        RangeTerm r;
        bool only;
        if (n > 64 && best_range(sc, t, where, &r, &only) && range_rows(t, &r, sc->ctx->arena) < n / 8) return false;
    }
    sc->ix = pos;
    sc->ix_n = n;
    sc->ix_key = colidx_key(t, col, &sc->ix_nkey);
    sc->narrowed = true;
    /* the rows compare equal to the converted key exactly when the term
     * is true (index_term), so a WHERE of just this term needs no test;
     * = NULL is never true, but NULL rows compare equal to a NULL key */
    sc->exact = where == term && key.type != VT_NULL;
    char ix[160];
    colidx_describe(t, col, ix, sizeof ix);
    plan_note(sc->ctx->db, "SEARCH %s USING %s (%s=?)", sc->sl->src[0].name, ix, t->cols[col].name);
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

/* The values of the IN term w on a column of affinity caff, as the
 * comparison converts them, NULLs left out: a list's take the column's
 * affinity (they have none); a subquery (not one that depends on the row:
 * a dry run binds it first, as check_unrun) runs once for the statement
 * and its column's affinity counts too (eval.c compare_affinity). False
 * when the comparison would convert the column's side, the values are not
 * to be had now (the WHERE reports errors), or a subquery gives more than
 * max of them (lookups would cost more than a scan). */
static bool in_list(EvalCtx *ctx, const Expr *w, int caff, size_t max, Value **vals, int *n) {
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    const Value *src = NULL;
    size_t m = (size_t)w->nargs;
    int fb = -1; /* the other side's affinity (VALUES: none) */
    bool ok = true;
    if (w->sub) {
        Select *sub = w->sub;
        ok = ctx->subquery && (sub->ran || check_unrun(ctx, (Expr *)w)) && !sub->correlated &&
             ctx->subquery(ctx, w, 0, &src, &m) && m <= max && m < INT32_MAX;
        const Expr *r0 = ok ? sub->res0 : NULL;
        if (r0 && r0->kind == EX_SUBQUERY) ok = false; /* (its affinity is another query's) */
        if (ok && in_select_coll(w) != COLL_BINARY) ok = false; /* (the index is in BINARY order) */
        fb = !r0 ? -1 : r0->kind == EX_COLUMN ? r0->aff : r0->kind == EX_CAST ? r0->cast_aff : -1;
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
    if (!ok || (numeric_aff(fb) && !numeric_aff(caff))) return false; /* (the column's side would become a number) */
    *vals = vk;
    *n = o;
    return true;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static int cmp_value(const void *a, const void *b) { return value_compare(*(const Value *)a, *(const Value *)b); }

/* The rowids of an IN list on the rowid, sorted, each once. */
static bool rowid_in(EvalCtx *ctx, const Expr *w, size_t max, int64_t **ids, int *n) {
    Value *vals;
    int nv;
    if (!in_list(ctx, w, AFF_INTEGER, max, &vals, &nv)) return false;
    int64_t *ik = arena_alloc_raw(ctx->arena, ((size_t)nv + 1) * sizeof *ik);
    int m = 0;
    for (int i = 0; i < nv; i++) {
        Value v = apply_affinity(ctx->arena, vals[i], AFF_NUMERIC); /* (3.0 is rowid 3) */
        if (v.type == VT_INT) ik[m++] = v.u.i; /* (2.5, 1e300, 'x', x'00' equal no rowid) */
    }
    qsort(ik, (size_t)m, sizeof *ik, cmp_i64);
    int o = 0;
    for (int i = 0; i < m; i++) {
        if (!o || ik[i] != ik[o - 1]) ik[o++] = ik[i];
    }
    *ids = ik;
    *n = o;
    return true;
}

/* The values of an IN list on an indexed column (in_list). */
static bool in_values(EvalCtx *ctx, const Expr *w, size_t max, Value **vals, int *n) {
    return in_list(ctx, w, w->a->aff, max, vals, n);
}

/* Lookups beat a scan for at most this many values of a subquery. */
static size_t lookups_max(const Table *t) {
    return (size_t)((t->rows.len > t->root_rows ? t->rows.len : t->root_rows) / 8 + 64);
}

/* `col IN (list)`: the positions of the rows whose key is in the list, in
 * key order with each key once (as SQLite walks a sorted IN list). List
 * values have no affinity of their own; the column's converts them, as in
 * eval_in. The WHERE still runs on every row found. */
static bool narrow_by_in(Scan *sc, Table *t, const Expr *where) {
    const Expr *w = in_term(where, t);
    if (!w) return false;
    EvalCtx *ctx = sc->ctx;
    bool rowid = w->a->col == -1 || w->a->col == t->ipk;
    if (rowid && !colidx_rowid_ordered(t)) return false;
    Db *db = ctx->db;
    const size_t plan_at = db && db->plan ? db->plan->len : 0; /* (a subquery's notes go after this search's) */
    int n = 0;
    int64_t *ik = NULL;
    if (rowid && !rowid_in(ctx, w, lookups_max(t), &ik, &n)) return false;
    Value *vk = NULL;
    if (!rowid && !in_values(ctx, w, lookups_max(t), &vk, &n)) return false;
    size_t cap = 0, len = 0;
    uint32_t *pos = NULL;
    if (rowid) {
        pos = arena_alloc(ctx->arena, ((size_t)n + 1) * sizeof *pos);
        for (int i = 0; i < n; i++) {
            size_t lo = 0, hi = t->rows.len;
            while (lo < hi) {
                size_t mid = (lo + hi) / 2;
                if (t->rows.items[mid]->rowid < ik[i]) lo = mid + 1;
                else hi = mid;
            }
            if (lo < t->rows.len && t->rows.items[lo]->rowid == ik[i]) pos[len++] = (uint32_t)lo;
        }
    } else {
        qsort(vk, (size_t)n, sizeof *vk, cmp_value);
        for (int i = 0; i < n; i++) {
            if (i && value_compare(vk[i], vk[i - 1]) == 0) continue;
            const uint32_t *run;
            size_t m;
            if (!colidx_equal(t, w->a->col, vk[i], ctx->arena, &run, &m)) return false;
            if (len + m > cap) {
                size_t nc = (len + m) * 2 + 16;
                pos = arena_realloc(ctx->arena, pos, cap * sizeof *pos, nc * sizeof *pos);
                cap = nc;
            }
            if (m) memcpy(pos + len, run, m * sizeof *pos); /* pos is NULL until a key matches */
            len += m;
        }
        sc->ix_key = colidx_key(t, w->a->col, &sc->ix_nkey);
    }
    const size_t plan_len = db && db->plan ? db->plan->len : 0;
    if (rowid) {
        plan_note(ctx->db, "SEARCH %s USING INTEGER PRIMARY KEY (rowid=?) FOR IN-LIST", sc->sl->src[0].name);
    } else {
        char ix[160];
        colidx_describe(t, w->a->col, ix, sizeof ix);
        plan_note(ctx->db, "SEARCH %s USING %s (%s=?) FOR IN-LIST", sc->sl->src[0].name, ix,
                  t->cols[w->a->col].name);
    }
    if (db && db->plan && db->plan->len == plan_len + 1 && plan_len > plan_at) {
        const char *last = db->plan->items[db->plan->len - 1];
        memmove(db->plan->items + plan_at + 1, db->plan->items + plan_at, sizeof *db->plan->items * (db->plan->len - 1 - plan_at));
        db->plan->items[plan_at] = last;
    }
    static const uint32_t none = 0;
    sc->ix = pos ? pos : &none;
    sc->ix_n = len;
    sc->narrowed = true;
    return true;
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

static const Expr *rowid_in_term(const Expr *w, const Table *t) {
    if (w && w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = rowid_in_term(w->a, t);
        return e ? e : rowid_in_term(w->b, t);
    }
    const Expr *e = in_term(w, t);
    return e && (e->a->col == -1 || e->a->col == t->ipk) ? e : NULL;
}

bool scan_rowid_list(Scan *sc, Table *t, const Expr *where, const int64_t **ids, int *n) {
    const Expr *w = rowid_in_term(where, t);
    int64_t *ik;
    if (!w || !rowid_in(sc->ctx, w, lookups_max(t), &ik, n)) return false;
    *ids = ik;
    return true;
}

/* Bounds of all range terms on one indexed column (the first one's). */
static bool index_bounds(EvalCtx *ctx, Table *t, const Expr *w, int *col, KeyRange *k) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        bool a = index_bounds(ctx, t, w->a, col, k), b = index_bounds(ctx, t, w->b, col, k);
        return a || b;
    }
    RangeTerm r;
    if (!range_term(w, t, ctx, &r) || r.col < 0 || (*col >= 0 && *col != r.col)) return false;
    *col = r.col;
    if ((r.lo && r.lo->type == VT_NULL) || (r.hi && r.hi->type == VT_NULL)) {
        *k = (KeyRange){1, 0};
        return true;
    }
    uint64_t lo = r.lo ? colidx_prefix(*r.lo) : 1, hi = r.hi ? colidx_prefix(*r.hi) : UINT64_MAX;
    if (lo > k->lo) k->lo = lo;
    if (hi < k->hi) k->hi = hi;
    return true;
}

static const Expr *index_in_term(const Expr *w, const Table *t) {
    if (w && w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = index_in_term(w->a, t);
        return e ? e : index_in_term(w->b, t);
    }
    const Expr *e = in_term(w, t);
    return e && e->a->col >= 0 && e->a->col != t->ipk ? e : NULL;
}

static int cmp_range(const void *a, const void *b) {
    uint64_t x = ((const KeyRange *)a)->lo, y = ((const KeyRange *)b)->lo;
    return (x > y) - (x < y);
}

bool scan_index_need(Scan *sc, Table *t, const Expr *where, int *col, const KeyRange **ranges, int *n) {
    EvalCtx *ctx = sc->ctx;
    Value key;
    const Expr *term;
    KeyRange *r = arena_alloc(ctx->arena, sizeof *r);
    *ranges = r;
    *n = 1;
    if (index_term(where, t, ctx, col, &key, &term)) { /* (= NULL is never true) */
        if (key.type == VT_NULL) *n = 0;
        else r->lo = r->hi = colidx_prefix(key);
        return true;
    }
    const Expr *w = index_in_term(where, t);
    if (w) {
        Value *vals;
        if (!in_values(ctx, w, lookups_max(t), &vals, n)) return false;
        r = arena_alloc(ctx->arena, sizeof *r * ((size_t)*n + 1));
        for (int i = 0; i < *n; i++) r[i].lo = r[i].hi = colidx_prefix(vals[i]);
        qsort(r, (size_t)*n, sizeof *r, cmp_range);
        int o = 0;
        for (int i = 0; i < *n; i++) {
            if (!o || r[i].lo != r[o - 1].lo) r[o++] = r[i];
        }
        *n = o;
        *ranges = r;
        *col = w->a->col;
        return true;
    }
    *r = (KeyRange){1, UINT64_MAX};
    *col = -1;
    if (!index_bounds(ctx, t, where, col, r)) return false;
    if (r->lo > r->hi) *n = 0;
    return true;
}

void scan_narrow(Scan *sc, const Expr *where) {
    if (sc->done) return;
    if (!cold_fill(sc, where)) {
        sc->failed = true;
        return;
    }
    if (sc->sl->n > 1) {
        access_plan_order(sc, where);
        access_plan_join(sc, where);
        access_plan_outer(sc);
        access_plan_semi(sc, where);
        early_plan(sc);
    }
    if (sc->sl->n != 1) return;
    Table *t = sc->sl->src[0].t;
    if (t->stream) return;
    int64_t key;
    if (t->fts && scan_narrow_match(sc, t, where)) return;
    if (t->rows.len == 0 || t->gen) return; /* (a recursive CTE whose rows come on demand: plain scan) */
    if (!rowid_term(where, t, sc->ctx, &key)) {
        if (!narrow_by_index(sc, t, where) && !narrow_by_in(sc, t, where)) narrow_by_range(sc, t, where);
        if (!sc->narrowed) scan_vec_below(sc, where);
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

