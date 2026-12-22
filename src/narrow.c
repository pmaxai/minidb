/* One-table scans: which rows can pass WHERE (or be among the first k)
 * without looking at all of them: rowid and column index lookups, ranges,
 * IN lists, keyword postings, column copies (scan_narrow, exec_int.h). */
#include "cold.h"
#include "colindex.h"
#include "exec_int.h"
#include "colcache.h"
#include "fts.h"
#include "fts_cold.h"
#include "fts_index.h"
#include "fts_match.h"
#include "fts_query.h"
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
        TableKey ak = {.cols = xmalloc(sizeof(int)), .n = 1}; /* automatic: never listed */
        ak.cols[0] = col->col;
        vec_push(&t->auto_keys, ak);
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
    else if (c->col >= 0 && colidx_covers(t, c->col)) *col = c->col;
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

static bool narrow_by_range(Scan *sc, Table *t, const Expr *where) {
    RangeTerm r;
    if (!range_term(where, t, sc->ctx, &r)) return false;
    const bool only_terms = range_tighten(where, t, sc->ctx, &r);
    if (r.col < 0) {
        size_t from, to;
        if (!colidx_rowid_span(t, r.lo, r.lo_strict, r.hi, r.hi_strict, &from, &to)) return false;
        sc->next = from;
        sc->end = to;
        plan_note(sc->ctx->db, "SEARCH %s USING INTEGER PRIMARY KEY (%s)", sc->sl->src[0].name,
                  range_text(&r, "rowid", sc->ctx->arena));
    } else if (colidx_range(t, r.col, r.lo, r.lo_strict, r.hi, r.hi_strict, &sc->ix, &sc->ix_n)) {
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
    if (col == t->ipk || !colidx_range(t, col, NULL, false, NULL, false, &sc->ix, &sc->ix_n)) return false;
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

static bool narrow_by_index(Scan *sc, Table *t, const Expr *where) {
    int col;
    Value key;
    const uint32_t *pos;
    size_t n;
    const Expr *term;
    if (!index_term(where, t, sc->ctx, &col, &key, &term) || !colidx_equal(t, col, key, sc->ctx->arena, &pos, &n)) return false;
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
    if (!(c->col == -1 || c->col == t->ipk || (c->col >= 0 && colidx_covers(t, c->col)))) return NULL;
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

/* A `t MATCH constant` term of an AND chain on this fts5 table. */
const Expr *fts_match_term(const Expr *w, const Table *t) {
    if (!w) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = fts_match_term(w->a, t);
        return e ? e : fts_match_term(w->b, t);
    }
    if (w->kind != EX_MATCH || !w->fts || fts_match_table(w->fts) != t || !w->b || !w->b->konst) return NULL;
    return w;
}

bool fts_by_rank(const Expr *e, const FtsMatchCache *fc) {
    return e && e->kind == EX_FTS_AUX && e->fts_slot && *e->fts_slot == fc && !fc->and_prev &&
           (e->fts_fn == FTS_FN_RANK || (e->fts_fn == FTS_FN_BM25 && e->nargs == 1));
}

static void note_ranked(Db *db, int64_t k, const Expr *e) {
    plan_note(db, "TOP %lld BY %s FROM THE POSTINGS", (long long)k, e->fts_fn == FTS_FN_RANK ? "rank" : "bm25()");
}

/* `t MATCH q`: only the rows the posting index finds for q (a superset of
 * the matching rows, in row order); WHERE still tests each exactly. */
static bool narrow_by_match(Scan *sc, Table *t, const Expr *where) {
    const Expr *w = fts_match_term(where, t);
    if (!w) return false;
    EvalCtx *ctx = sc->ctx;
    fts_index_offer(ctx->db, t);
    FtsIndex *ix = fts_index_get(t, ctx->arena);
    if (!ix || fts_index_is_cold(ix)) return false; /* (the stand-in has only rows that match) */
    Value q;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, w->b, &q);
    FqNode *tree = ok ? fts_match_query(ctx, w->fts, q) : NULL;
    size_t n;
    if (tree && w == where && fts_by_rank(sc->topk_e, w->fts) && sc->topk_k > 0 &&
        fts_rank_one_word(ctx, w->fts, q, (size_t)sc->topk_k, &sc->ix, &n)) {
        ctx->err = saved;
        sc->ix_n = n;
        sc->narrowed = true;
        plan_note(ctx->db, "SEARCH %s USING FTS5 POSTINGS (MATCH)", sc->sl->src[0].name);
        note_ranked(ctx->db, sc->topk_k, sc->topk_e);
        return true;
    }
    ctx->err = saved;
    if (!tree) return false; /* WHERE reports it */
    /* `col MATCH q`: q's NOT must not drop rows whose other columns hold
     * its right side (the restricted tree is not exact: no subtraction) */
    if (w->fts->only_col >= 0) tree = fts_query_restrict(ctx->arena, tree, t->fts->ncols, w->fts->only_col);
    FtsCand c = fts_index_candidates(ix, tree, ctx->arena);
    if (c.all) return false;
    /* copied: a later statement step may rebuild the index */
    uint32_t *pos = arena_alloc_raw(ctx->arena, sizeof *pos * (c.n + 1));
    if (c.n) memcpy(pos, c.pos, sizeof *pos * c.n);
    fts_index_positions(ix, pos, c.n);
    sc->ix = pos;
    sc->ix_n = c.n;
    sc->narrowed = true;
    sc->match = w;
    plan_note(ctx->db, "SEARCH %s USING FTS5 POSTINGS (MATCH)", sc->sl->src[0].name);
    return true;
}

bool scan_rank_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k) {
    const Expr *w = sc->match;
    if (!w || !sc->ix || w != s->where || s->distinct || s->norder < 1 || k < 0) return true;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    FtsMatchCache *fc = w->fts;
    if (!fts_by_rank(e, fc)) return true;
    EvalCtx *ctx = sc->ctx;
    Value q;
    if (!eval_expr(ctx, w->b, &q)) return false;
    const uint32_t *pos;
    size_t n;
    /* sc->ix: the candidates of this very MATCH (narrow_by_match) */
    if (!fts_match_topk(ctx, fc, q, sc->ix, sc->ix_n, (size_t)k, s->order[0].desc, true, &pos, &n)) {
        return ctx->err->code == NULL; /* unusable without an error: scan all candidates */
    }
    sc->ix = pos;
    sc->ix_n = n;
    note_ranked(ctx->db, k, e);
    return true;
}

/* filter_scan columns: a full scan of a big table whose WHERE starts
 * with `column op number` terms walks only the rows those terms do not
 * reject (found in contiguous column copies when the scan starts, after
 * the other access decisions); WHERE still runs on each row. */
enum { CC_MIN_ROWS = 2048, CC_TERMS = 8 };

static void cc_prepare(Scan *sc, const Table *t, const Expr *where) {
    if (!where || t->rows.len < CC_MIN_ROWS || !colcache_on()) return;
    NumTerm *nt = arena_alloc(sc->ctx->arena, sizeof(NumTerm) * CC_TERMS);
    bool all;
    int n = colcache_terms(sc->ctx, where, t, nt, CC_TERMS, true, &all);
    if (n > 0) {
        sc->cc_all = all;
        sc->cc_terms = nt;
        sc->cc_n = n;
    }
}

/* Blocks keep an early stop (LIMIT without ORDER BY) cheap. */
enum { CC_BLOCK = 4096 };

void scan_cc_start(Scan *sc, Table *t) {
    enum { FEW = 512 };
    size_t n = t->rows.len;
    if (n < CC_MIN_ROWS || n >= CC_UNDECIDED || sc->exact || sc->covering) return;
    sc->cc_lo = sc->cc_bn = sc->cc_bi = 0;
    sc->cc_end = n;
    sc->cc_step = 64;
    if (sc->ix || sc->narrowed || sc->reverse) {
        /* rows an index or a range of rowids found, or from the end on:
         * worth it for many, with copies at hand */
        sc->cc_lo = sc->next;
        sc->cc_end = sc->ix ? sc->ix_n : sc->reverse ? sc->rev_hi - sc->rev_lo : sc->end < n ? sc->end : n;
        const size_t rows = sc->cc_end > sc->cc_lo ? sc->cc_end - sc->cc_lo : 0;
        if (rows < FEW || !colcache_worth(t, sc->cc_terms, sc->cc_n, rows)) return;
    }
    sc->cc_buf = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * CC_BLOCK * 2);
    sc->cc_on = true;
}

/* The next block's rows into cc_buf; false: the copies cannot be read. */
static bool cc_fill(Scan *sc, Table *t) {
    size_t m, step = CC_BLOCK;
    if (sc->ix || sc->reverse) { /* (small blocks first: a LIMIT may need few) */
        step = sc->cc_step;
        if (sc->cc_step < CC_BLOCK) sc->cc_step *= 2;
    }
    const size_t hi = sc->cc_end - sc->cc_lo > step ? sc->cc_lo + step : sc->cc_end;
    if (!sc->ix && sc->reverse) {
        m = colcache_filter(t, sc->cc_terms, sc->cc_n, sc->rev_hi - hi, sc->rev_hi - sc->cc_lo, !sc->cc_all, sc->cc_buf);
        for (size_t i = 0; m != (size_t)-1 && i < m / 2; i++) {
            const uint32_t x = sc->cc_buf[i];
            sc->cc_buf[i] = sc->cc_buf[m - 1 - i];
            sc->cc_buf[m - 1 - i] = x;
        }
    } else if (sc->ix) {
        const uint32_t *pos = sc->ix + sc->cc_lo;
        if (sc->reverse) {
            uint32_t *back = sc->cc_buf + CC_BLOCK;
            for (size_t i = sc->cc_lo; i < hi; i++) back[i - sc->cc_lo] = sc->ix[sc->ix_n - 1 - i];
            pos = back;
        }
        m = colcache_filter_at(t, sc->cc_terms, sc->cc_n, pos, hi - sc->cc_lo, !sc->cc_all, sc->cc_buf);
    } else {
        m = colcache_filter(t, sc->cc_terms, sc->cc_n, sc->cc_lo, hi, !sc->cc_all, sc->cc_buf);
    }
    if (m == (size_t)-1) return false;
    sc->cc_lo = hi;
    sc->cc_bn = m;
    sc->cc_bi = 0;
    return true;
}

/* The next row position of a cc scan, or SIZE_MAX at the end (or when
 * the copies cannot be read: then the rest is scanned row by row). */
size_t scan_cc_next(Scan *sc, Table *t) {
    while (sc->cc_bi >= sc->cc_bn) {
        if (sc->cc_lo >= sc->cc_end) return SIZE_MAX;
        if (!cc_fill(sc, t)) {
            sc->cc_on = sc->exact = false;
            sc->next = sc->cc_lo + 1;
            if (!sc->ix) return sc->reverse ? sc->rev_hi - 1 - sc->cc_lo : sc->cc_lo;
            return sc->ix[sc->reverse ? sc->ix_n - 1 - sc->cc_lo : sc->cc_lo];
        }
    }
    if (sc->cc_bi + 16 < sc->cc_bn) { /* (rows are spread over memory) */
        __builtin_prefetch(&t->rows.items[sc->cc_buf[sc->cc_bi + 16] & ~CC_UNDECIDED]);
        __builtin_prefetch(t->rows.items[sc->cc_buf[sc->cc_bi + 8] & ~CC_UNDECIDED]);
    }
    const uint32_t p = sc->cc_buf[sc->cc_bi++];
    sc->exact = sc->cc_all && !(p & CC_UNDECIDED); /* (decided by the copies: WHERE need not run) */
    return p & ~CC_UNDECIDED;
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
        access_plan_semi(sc, where);
    }
    if (sc->sl->n != 1) return;
    Table *t = sc->sl->src[0].t;
    if (t->stream) return;
    int64_t key;
    if (t->fts && narrow_by_match(sc, t, where)) return;
    if (t->rows.len == 0 || t->gen) return; /* (a recursive CTE whose rows come on demand: plain scan) */
    if (!rowid_term(where, t, sc->ctx, &key)) {
        if (!narrow_by_index(sc, t, where) && !narrow_by_in(sc, t, where)) narrow_by_range(sc, t, where);
        if (!sc->exact) cc_prepare(sc, t, where);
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

