/* The rows whose ORDER BY term is among its k best different values: all
 * that GROUP BY … ORDER BY key … LIMIT k and SELECT DISTINCT … ORDER BY
 * key … LIMIT k can need (every value of the term gives at least one row
 * of the result); of a query without either the k best rows by it. Found from the term's column copy; WHERE is only
 * evaluated for rows that would get in. The scan then visits these rows
 * alone. (Statement memory only.) */
#include <stdlib.h>
#include <string.h>

#include "colbounds.h"
#include "colcache.h"
#include "colexpr.h"
#include "computed.h"
#include "astwalk.h"
#include "exec_int.h"

enum { MOST_KEYS = 1024, MOST_ROWS = 16384, SORTED = ROWS_FROM(64), SAMPLE = ROWS_FROM(512), MIN_ROWS = ROWS_FROM(LARGE_TABLE_ROWS) };

typedef struct TopKey {
    uint64_t u;      /* numbers in the order of their values; the first bytes of texts */
    const Value *v;  /* a text that has more (else NULL) */
    uint32_t x;      /* TopKeys.rows: whose it is, in the scan's order */
} TopKey;

typedef struct TopKeys {
    const Table *t;
    int col;         /* texts: their column */
    ColView view;
    uint8_t class;   /* the kind of all values: 1 integers, 2 reals, 4 texts */
    bool desc;
    bool rows;       /* the k best rows are wanted, not values: of equal ones the first in the scan */
    bool all;        /* the values are all in their u */
    bool heaped;     /* many rows: best has up to twice k of them, in no order, before the k best stay */
    size_t n, k;
    TopKey *best;    /* the n ≤ k best so far, best first */
    TopKey cut;      /* there are k rows as good as that, */
    bool has_cut, strict; /* … if it is known; … each of them before those to come */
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

enum { BLOCK = 64 };

/* Which of the rows p … p + BLOCK - 1 could be as good as the worst of the
 * k best (the others need no look): their places in the block; how many. */
static size_t block_good(const TopKeys *w, size_t p, uint8_t *at) {
    const uint64_t *v = (const uint64_t *)(const void *)w->view.iv + p, sign = 1ull << 63, turn = w->desc ? ~0ull : 0;
    const bool full = !w->heaped && w->n == w->k, strict = full || w->strict;
    const uint64_t most = (full ? w->best[w->n - 1].u : w->cut.u) ^ turn, limit = w->class == 2 && most == ~sign ? sign : most; /* (-0.0 counts as 0.0) */
    const uint64_t last = strict && w->rows && w->all && limit ? limit - 1 : limit; /* (an equal one comes later) */
    uint64_t u[BLOCK], any = 0;
    if (w->class == 1) {
        for (int i = 0; i < BLOCK; i++) u[i] = v[i] ^ sign ^ turn;
    } else if (w->class == 2) {
        for (int i = 0; i < BLOCK; i++) u[i] = v[i] ^ ((0 - (v[i] >> 63)) | sign) ^ turn;
    } else {
        for (int i = 0; i < BLOCK; i++) u[i] = v[i] ^ turn;
    }
    for (int i = 0; i < BLOCK; i++) any |= u[i] <= last;
    size_t n = 0;
    for (int i = 0; i < BLOCK && any; i++) {
        at[n] = (uint8_t)i;
        n += u[i] <= last;
    }
    return n;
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
        if (!c && !w->rows) {
            *found = true;
            return mid;
        }
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return lo;
}

/* a before b, or the same but earlier in the scan. */
static inline bool goes_first(const TopKeys *w, const TopKey *a, const TopKey *b) {
    const int c = key_cmp(w, a, b);
    return c < 0 || (!c && a->x < b->x);
}

/* Of the rows in best (heaped) the k best stay, the last of them behind the others: the cut. */
static void only_best(TopKeys *w) {
    size_t lo = 0, hi = w->n;
    const size_t at = w->k - 1;
    if (w->n < w->k) return;
    while (hi - lo > 1) { /* (the k-th is in lo … hi - 1) */
        const TopKey mid = w->best[lo + (hi - lo) / 2];
        size_t i = lo, j = hi - 1;
        for (;;) {
            while (goes_first(w, &w->best[i], &mid)) i++;
            while (goes_first(w, &mid, &w->best[j])) j--;
            if (i >= j) break;
            const TopKey t = w->best[i];
            w->best[i++] = w->best[j];
            w->best[j--] = t;
        }
        if (at < i) hi = i;
        else if (at > i || i > j) lo = i + (i == j);
        else break;
    }
    w->n = w->k;
    w->cut = w->best[at];
    w->has_cut = w->strict = true;
}

/* Would the row's value be one more of the best (its place in *at)? */
static inline bool is_better(const TopKeys *w, const TopKey *key, size_t *at) {
    if (w->heaped) {
        *at = w->n;
        return !w->has_cut || key_cmp(w, key, &w->cut) < (w->strict ? 0 : 1);
    }
    if (w->n == w->k ? key_cmp(w, key, &w->best[w->n - 1]) >= 0 : w->has_cut && key_cmp(w, key, &w->cut) > 0) return false;
    bool found;
    *at = place_of(w, key, &found);
    return !found;
}

static void put_in(TopKeys *w, const TopKey *key, size_t at) {
    if (w->heaped) {
        w->best[w->n++] = *key;
        if (w->n == 2 * w->k) only_best(w);
        return;
    }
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

/* The best k of the last rows are a bound for all: the newest rows, wanted most
 * often, come last, and each row before them would be one of the best so far. */
static void cut_by_last(TopKeys *w, EvalCtx *ctx, Expr *where, const uint32_t *ix, size_t lo, size_t hi) {
    const size_t some = w->k * 4 > SAMPLE ? w->k * 4 : SAMPLE;
    if (hi - lo < some * 4) return;
    TopKeys last = *w;
    last.best = arena_alloc_raw(ctx->arena, sizeof(TopKey) * (2 * w->k + 1));
    for (size_t x = hi - some; x < hi; x++) {
        const size_t p = ix ? ix[x] : x;
        TopKey key = {0};
        size_t at;
        if (!w->view.kind[p] || !key_at(w, p, &key) || !is_better(&last, &key, &at) || (where && !row_passes(ctx, w->t, where, p))) continue;
        key.x = (uint32_t)(x - lo);
        put_in(&last, &key, at);
    }
    if (last.heaped) only_best(&last);
    w->has_cut = last.n >= w->k; /* (they come again: not strict) */
    if (w->has_cut) w->cut = last.best[w->k - 1];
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
    all.rows = false;
    all.best = arena_alloc_raw(a, sizeof(TopKey) * (some + 1));
    all.k = some;
    for (size_t i = 0; i < some; i++) {
        const size_t x = lo + spread(i, m), p = ix ? ix[x] : x;
        TopKey key = {0};
        size_t at;
        if (!w->view.kind[p]) continue;
        if (!key_at(w, p, &key)) return false;
        if (is_better(&all, &key, &at)) put_in(&all, &key, at);
    }
    return all.n >= w->k * 4;
}

/* Do more rows than it pays to pick out seem to have the best value? */
static bool best_is_common(const TopKeys *w, const uint32_t *ix, size_t lo, size_t m) {
    TopKey best = {0}, key = {0};
    size_t have = 0;
    for (size_t i = 0; i < SAMPLE; i++) {
        const size_t x = lo + spread(i, m), p = ix ? ix[x] : x;
        if (!w->view.kind[p] || !key_at(w, p, &key)) continue;
        const int c = have ? key_cmp(w, &key, &best) : -1;
        if (c < 0) best = key;
        have = c < 0 ? 1 : have + (c == 0);
    }
    return have > SAMPLE / 8;
}

/* The key's values from the copy of its column, or computed from copies. */
static bool keys_view(Scan *sc, const Expr *e, Table *t, const uint32_t *ix, size_t rows, TopKeys *w) {
    w->col = -1;
    if (e->kind == EX_COLUMN) {
        if (e->depth || e->col < 0 || e->col >= t->ncols || e->coll) return false;
        w->col = e->col;
        return rows == t->rows.len ? colcache_view(t, e->col, &w->view) : colcache_view_cheap(t, e->col, rows, &w->view); /* (all rows would be read anyway) */
    }
    if (rows * (ix ? 32 : 2) < t->rows.len) return false;
    const ColExpr *x = colexpr_of(sc->ctx, e, t, rows);
    return x && x->text == -1 && (x->ndist || rows * 2 >= t->rows.len) && colexpr_view(sc->ctx, x, t, ix, rows, &w->view);
}

/* The rows of WHERE, if all its terms compare numbers of columns with constants. */
static bool filtered(Scan *sc, Expr *where, Table *t, const uint32_t **ix, size_t *hi) {
    NumTerm nt[8];
    bool every;
    const int n = colcache_terms(sc->ctx, where, t, 0, nt, 8, &every);
    if (n <= 0 || !every) return false;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * (t->rows.len + 1));
    size_t m = colcache_filter(t, nt, n, 0, t->rows.len, false, pos);
    if (m == (size_t)-1 || !colcache_settle(sc->ctx, where, t, pos, &m)) return false;
    *ix = pos;
    *hi = m;
    return true;
}

/* No value of the copies that stand in w for expressions could not be had. */
static bool all_had(const Expr *w, Table *t) {
    if (!w) return true;
    if (w->kind == EX_COLUMN && w->col >= COMPUTED) {
        ColView v;
        size_t count[5];
        if (!colcache_view_cheap(t, w->col, t->rows.len, &v)) return false;
        colcache_kinds(&v, NULL, 0, t->rows.len, count);
        return !count[3];
    }
    return all_had(w->a, t) && all_had(w->b, t) && all_had(w->c, t);
}

/* Is WHERE an error for no row, as far as can be told? It is if there are
 * copies of the json_extract() and the like in it, and all rows have a value. */
static bool cannot_fail(EvalCtx *ctx, const Expr *w, Table *t) {
    if (w->kind == EX_BINARY && w->op == OP_AND) return cannot_fail(ctx, w->a, t) && cannot_fail(ctx, w->b, t);
    if (!early_may_fail(w, t)) return true;
    const Expr *x = computed_term(ctx, w, t, 0);
    return x && !early_may_fail(x, t) && all_had(x, t);
}

bool scan_top_keys(Scan *sc, Expr *where, const Expr *e, const OrderTerm *by, int64_t k, TopWant want) {
    if (sc->sl->n != 1 || sc->started || sc->done || sc->failed || sc->reverse || sc->covering || k < 1 || k > (want == TOP_VALUES ? MOST_KEYS : MOST_ROWS) || !colcache_on()) return false;
    Table *t = sc->sl->src[0].t;
    EvalCtx *ctx = sc->ctx;
    const Db *db = ctx->db;
    const size_t n = t->rows.len;
    if (expr_collation(e) || expr_collation(by->e)) return false;
    if (t->fts || t->gen || t->stream || (db && (db->plan || db->dry)) || n < MIN_ROWS || n >= CC_UNDECIDED) return false;
    const uint32_t *ix = sc->ix;
    size_t lo = !ix && sc->narrowed ? sc->next : 0, hi = ix ? sc->ix_n : sc->narrowed && sc->end < n ? sc->end : n;
    if (hi < lo + MIN_ROWS) return false;
    if (where && !(sc->narrowed && sc->exact) && !cannot_fail(ctx, where, t)) return false; /* (it is an error to look at them all) */
    TopKeys w = {.t = t, .desc = by->desc, .k = (size_t)k};
    bool exact = !where || (sc->narrowed && sc->exact);
    const bool plain = e->kind == EX_COLUMN;
    if (plain && !keys_view(sc, e, t, NULL, hi - lo, &w)) return false;
    if (!exact && !sc->narrowed && filtered(sc, where, t, &ix, &hi)) {
        exact = true;
        lo = 0;
    }
    for (size_t x = lo; x < hi && ix; x++) {
        if (ix[x] >= n) return false;
    }
    if (!plain && exact && want != TOP_VALUES && scan_by_bounds(sc, e, by, ix ? ix + lo : NULL, lo, hi - lo, (size_t)k)) {
        sc->exact = where != NULL;
        return true;
    }
    if (!plain && !keys_view(sc, e, t, ix ? ix + lo : NULL, hi - lo, &w)) return false; /* (distances only of these) */
    /* the kind of the values, and whether there are NULLs */
    const size_t m = hi - lo;
    size_t count[5];
    colcache_kinds(&w.view, ix, lo, m, count);
    const size_t nulls = count[0], some = m - nulls;
    w.class = count[1] == some ? 1 : count[2] == some ? 2 : count[4] == some ? 4 : 0;
    if (!some || !w.class || (w.class == 4 && w.col < 0)) return false; /* (mixed: whoever sorts them) */
    const bool with_nulls = nulls && (by->nulls ? by->nulls == 1 : !by->desc);
    w.rows = want != TOP_VALUES && !with_nulls;
    if (!w.rows && w.k > MOST_KEYS) return false;
    w.heaped = w.rows && w.k > SORTED;
    w.best = arena_alloc_raw(ctx->arena, sizeof(TopKey) * ((w.heaped ? 2 : 1) * w.k + 1));
    w.all = w.class == 1 || (w.class == 4 && colcache_short_texts(t, w.col));
    if (w.rows ? m / 8 < w.k || (want == TOP_EQUALS && best_is_common(&w, ix, lo, m)) : !sample_varies(&w, ix, lo, hi, ctx->arena)) return false;
    if (w.rows) cut_by_last(&w, ctx, exact ? NULL : where, ix, lo, hi);
    /* the best values: of a few rows from all over first, then of all */
    size_t tests = 0, passed = 0;
    const size_t trial = expr_has_subquery(where) ? 100 : 1000;
    uint8_t good[BLOCK];
    for (size_t i = w.rows ? SAMPLE : 0; i < SAMPLE + m;) { /* (a row is there but once) */
        size_t some_good = 1, from = i;
        good[0] = 0;
        if (i >= SAMPLE && !ix && ((!w.heaped && w.n == w.k) || w.has_cut) && i + BLOCK <= SAMPLE + m) {
            some_good = block_good(&w, lo + i - SAMPLE, good);
            i += BLOCK;
        } else {
            i++;
        }
        for (size_t g = 0; g < some_good; g++) {
            const size_t x = from < SAMPLE ? lo + spread(from, m) : lo + (from - SAMPLE) + good[g], p = ix ? ix[x] : x;
            TopKey key = {0};
            size_t at;
            if (!w.view.kind[p] || !key_at(&w, p, &key) || !is_better(&w, &key, &at)) continue;
            if (!exact) {
                if (++tests > trial && (tests > passed * 64 || tests > m / 16)) return false; /* (few rows pass WHERE) */
                if (!row_passes(ctx, t, where, p)) continue;
                passed++;
            }
            key.x = (uint32_t)(x - lo);
            put_in(&w, &key, at);
        }
    }
    if (w.heaped) only_best(&w);
    if (w.n < w.k) return false;
    /* the rows with these values, and the NULLs if they come first (at most one value more) */
    const size_t most = want == TOP_VALUES ? m / 2 : m / 8; /* (one here and there costs more than one after the other) */
    uint32_t *rows = arena_alloc_raw(ctx->arena, sizeof(uint32_t) * (most + w.k + 1));
    size_t got = 0;
    const bool these = w.rows && want == TOP_ROWS;
    for (; got < w.k && these; got++) rows[got] = w.best[got].x;
    if (these) u32_sort(rows, got);
    for (size_t g = 0; g < got; g++) rows[g] = ix ? ix[lo + rows[g]] : (uint32_t)lo + rows[g];
    w.rows = false; /* (their equals, too) */
    for (size_t x = these ? hi : lo; x < hi;) {
        size_t some_good = 1;
        const size_t from = x;
        good[0] = 0;
        if (!ix && !with_nulls && x + BLOCK <= hi) {
            some_good = block_good(&w, x, good);
            x += BLOCK;
        } else {
            x++;
        }
        for (size_t g = 0; g < some_good; g++) {
            const size_t p = ix ? ix[from] : from + good[g];
            TopKey key = {0};
            if (w.view.kind[p] ? !key_at(&w, p, &key) || key_cmp(&w, &key, &w.best[w.n - 1]) > 0 : !with_nulls) continue;
            if (got == most) return false;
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
