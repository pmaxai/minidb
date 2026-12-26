/* The rows whose ORDER BY term is among its k best different values: all
 * that GROUP BY … ORDER BY key … LIMIT k and SELECT DISTINCT … ORDER BY
 * key … LIMIT k can need (every value of the term gives at least one row
 * of the result). Found from the term's column copy; WHERE is only
 * evaluated for rows that would get in. The scan then visits these rows
 * alone. (Statement memory only.) */
#include <stdlib.h>
#include <string.h>

#include "colcache.h"
#include "colexpr.h"
#include "astwalk.h"
#include "exec_int.h"

enum { MOST_KEYS = 1024, SAMPLE = ROWS_FROM(512), MIN_ROWS = ROWS_FROM(LARGE_TABLE_ROWS) };

typedef struct TopKey {
    uint64_t u;      /* numbers in the order of their values; the first bytes of texts */
    const Value *v;  /* a text that has more (else NULL) */
} TopKey;

typedef struct TopKeys {
    const Table *t;
    int col;         /* texts: their column */
    ColView view;
    uint8_t class;   /* the kind of all values: 1 integers, 2 reals, 4 texts */
    bool desc;
    size_t n, k;
    TopKey *best;    /* the n ≤ k best so far, best first */
} TopKeys;

/* The value of row p, not NULL; false: of another kind than the others. */
static inline bool key_at(const TopKeys *w, size_t p, TopKey *key) {
    if (w->view.kind[p] != w->class) return false;
    uint64_t u = (uint64_t)w->view.iv[p];
    key->v = NULL;
    if (w->class == 1) {
        u ^= 1ull << 63;
    } else if (w->class == 2) {
        if (!(u << 1)) u = 0; /* -0.0 = 0.0 */
        u = u >> 63 ? ~u : u | 1ull << 63;
    } else {
        key->v = &w->t->rows.items[p]->vals[w->col];
    }
    key->u = u;
    return true;
}

/* < 0: a comes before b in the ORDER BY. (Texts are only looked at when their first bytes are the same.) */
static inline int key_cmp(const TopKeys *w, const TopKey *a, const TopKey *b) {
    int c = (a->u > b->u) - (a->u < b->u);
    if (!c && a->v) c = value_compare(*a->v, *b->v);
    return w->desc ? -c : c;
}

/* Its place among the best; *found: it is one of them. */
static size_t place_of(const TopKeys *w, const TopKey *key, bool *found) {
    size_t lo = 0, hi = w->n;
    *found = false;
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        const int c = key_cmp(w, key, &w->best[mid]);
        if (!c) {
            *found = true;
            return mid;
        }
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

/* Would the row's value be one more of the best (its place in *at)? */
static inline bool is_better(const TopKeys *w, const TopKey *key, size_t *at) {
    if (w->n == w->k && key_cmp(w, key, &w->best[w->n - 1]) >= 0) return false;
    bool found;
    *at = place_of(w, key, &found);
    return !found;
}

static void put_in(TopKeys *w, const TopKey *key, size_t at) {
    if (w->n < w->k) w->n++;
    memmove(&w->best[at + 1], &w->best[at], sizeof *key * (w->n - 1 - at));
    w->best[at] = *key;
}

/* Does the row at p pass WHERE? An error counts as no (whoever reads the row reports it). */
static bool row_passes(EvalCtx *ctx, const Table *t, Expr *where, size_t p) {
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    ctx->row = t->rows.items[p]->vals;
    ctx->rowid = t->rows.items[p]->rowid;
    Value v;
    const bool ok = eval_expr(ctx, where, &v) && value_truth(v) == 1;
    *ctx = was;
    return ok;
}

/* The i-th of some places spread over 0 … m - 1 without a period (multiples of the golden ratio). */
static inline size_t spread(size_t i, size_t m) { return (size_t)((double)(i * 0x9E3779B97F4A7C15ull >> 11) * 0x1p-53 * (double)m); }

/* Do some rows, spread over all, show that the term has far more than k
 * values? (Else it is not worth looking for the best.) They go in as the
 * first ones: a bound that soon refuses nearly all others, also of rows in
 * the order opposite to ORDER BY's. */
static bool sample_varies(TopKeys *w, const uint32_t *ix, size_t lo, size_t hi, Arena *a) {
    const size_t some = w->k * 8 > SAMPLE ? w->k * 8 : SAMPLE, m = hi - lo;
    if (m < some * 4) return false;
    TopKeys all = *w;
    all.best = arena_alloc_raw(a, sizeof(TopKey) * (some + 1));
    all.k = some;
    for (size_t i = 0; i < some; i++) {
        const size_t x = lo + spread(i, m), p = ix ? ix[x] : x;
        TopKey key;
        size_t at;
        if (!w->view.kind[p]) continue;
        if (!key_at(w, p, &key)) return false;
        if (is_better(&all, &key, &at)) put_in(&all, &key, at);
    }
    return all.n >= w->k * 4;
}

/* The key's values from the copy of its column, or computed from copies. */
static bool keys_view(Scan *sc, const Expr *e, Table *t, size_t rows, TopKeys *w) {
    w->col = -1;
    if (e->kind == EX_COLUMN) {
        if (e->depth || e->col < 0 || e->col >= t->ncols || e->coll) return false;
        w->col = e->col;
        return rows == t->rows.len ? colcache_view(t, e->col, &w->view) : colcache_view_cheap(t, e->col, rows, &w->view); /* (all rows would be read anyway) */
    }
    if (rows * 2 < t->rows.len) return false;
    const ColExpr *x = colexpr_of(sc->ctx, e, t);
    return x && x->text == -1 && colexpr_view(sc->ctx, x, t, &w->view);
}

/* The rows of WHERE, if all its terms compare numbers of columns with constants. */
static bool filtered(Scan *sc, Expr *where, Table *t, const uint32_t **ix, size_t *hi) {
    NumTerm nt[8];
    bool every;
    const int n = colcache_terms(sc->ctx, where, t, nt, 8, &every);
    if (n <= 0 || !every) return false;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * (t->rows.len + 1));
    size_t m = colcache_filter(t, nt, n, 0, t->rows.len, false, pos);
    if (m == (size_t)-1 || !colcache_settle(sc->ctx, where, t, pos, &m)) return false;
    *ix = pos;
    *hi = m;
    return true;
}

bool scan_top_keys(Scan *sc, Expr *where, const Expr *e, const OrderTerm *by, int64_t k) {
    if (sc->sl->n != 1 || sc->started || sc->done || sc->failed || sc->reverse || sc->covering || k < 1 || k > MOST_KEYS || !colcache_on()) return false;
    Table *t = sc->sl->src[0].t;
    EvalCtx *ctx = sc->ctx;
    const Db *db = ctx->db;
    const size_t n = t->rows.len;
    if (expr_collation(e) || expr_collation(by->e)) return false;
    if (t->fts || t->gen || t->stream || (db && (db->plan || db->dry)) || n < MIN_ROWS || n >= CC_UNDECIDED) return false;
    const uint32_t *ix = sc->ix;
    size_t lo = !ix && sc->narrowed ? sc->next : 0, hi = ix ? sc->ix_n : sc->narrowed && sc->end < n ? sc->end : n;
    if (hi < lo + MIN_ROWS) return false;
    TopKeys w = {.t = t, .desc = by->desc, .k = (size_t)k};
    if (!keys_view(sc, e, t, hi - lo, &w)) return false;
    bool exact = !where || (sc->narrowed && sc->exact);
    if (!exact && !sc->narrowed && filtered(sc, where, t, &ix, &hi)) {
        exact = true;
        lo = 0;
    }
    /* the kind of the values, and whether there are NULLs */
    size_t nulls = 0, first = hi;
    for (size_t x = lo; x < hi; x++) {
        const size_t p = ix ? ix[x] : x;
        if (p >= n) return false;
        if (!w.view.kind[p]) nulls++;
        else if (first == hi) first = x;
        else if (w.view.kind[p] != w.view.kind[ix ? ix[first] : first]) return false; /* (mixed: whoever sorts them) */
    }
    if (first == hi) return false;
    w.class = w.view.kind[ix ? ix[first] : first];
    if ((w.class != 1 && w.class != 2 && w.class != 4) || (w.class == 4 && w.col < 0)) return false;
    w.best = arena_alloc_raw(ctx->arena, sizeof(TopKey) * (w.k + 1));
    if (!sample_varies(&w, ix, lo, hi, ctx->arena)) return false;
    /* the best values: of a few rows from all over first, then of all */
    size_t tests = 0, passed = 0;
    const size_t trial = expr_has_subquery(where) ? 100 : 1000;
    const size_t m = hi - lo;
    for (size_t i = 0; i < SAMPLE + m; i++) {
        const size_t x = i < SAMPLE ? lo + spread(i, m) : lo + (i - SAMPLE), p = ix ? ix[x] : x;
        TopKey key;
        size_t at;
        if (!w.view.kind[p] || !key_at(&w, p, &key) || !is_better(&w, &key, &at)) continue;
        if (!exact) {
            if (++tests > trial && (tests > passed * 64 || tests > m / 16)) return false; /* (few rows pass WHERE) */
            if (!row_passes(ctx, t, where, p)) continue;
            passed++;
        }
        put_in(&w, &key, at);
    }
    if (w.n < w.k) return false;
    /* the rows with these values, and the NULLs if they come first (at most one value more) */
    const bool with_nulls = nulls && (by->nulls ? by->nulls == 1 : !by->desc);
    uint32_t *rows = arena_alloc_raw(ctx->arena, sizeof(uint32_t) * (m / 2 + 1));
    size_t got = 0;
    for (size_t x = lo; x < hi; x++) {
        const size_t p = ix ? ix[x] : x;
        TopKey key;
        if (w.view.kind[p] ? key_at(&w, p, &key) && key_cmp(&w, &key, &w.best[w.n - 1]) <= 0 : with_nulls) {
            if (got == m / 2) return false;
            rows[got++] = (uint32_t)p;
        }
    }
    sc->ix = rows;
    sc->ix_n = got;
    sc->next = 0;
    sc->narrowed = true;
    sc->exact = where && exact;
    return true;
}
