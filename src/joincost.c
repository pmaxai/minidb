/* Loop order and estimated rows of joins, as SQLite's planner sees them
 * (access_plan_order, access_auto_levels in exec_int.h). */
#include "colindex.h"
#include "exec_int.h"
#include "hashjoin.h"

#include <string.h>

/* ---- loop order of a two-table inner join ----
 * SQLite's planner (no statistics: every table ~2^20 rows) puts inside
 * the table the other can look up best; a local WHERE term on a table
 * makes it a cheaper outer loop. Scored the same way, so that rows come
 * out in SQLite's order when nothing else orders them. */
enum {
    EST_N = 1 << 20,
    EST_LOG = 20,
    EST_AUTO = 47 /* an automatic index (built for 7 N log N) pays from so many rounds on: a scan costs 3 N */
};

/* How well level k (inner) can be looked up through w's `col = key`
 * terms with the other table outer: 3 rowid, 2 unique key, 1 index. */
static int lookup_quality(const SourceList *sl, const int *lvl, int k, const Expr *w) {
    if (!w) return 0;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        int a = lookup_quality(sl, lvl, k, w->a), b = lookup_quality(sl, lvl, k, w->b);
        return a > b ? a : b;
    }
    if (w->kind != EX_BINARY || w->op != OP_EQ) return 0;
    const Table *t = sl->src[k].t;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *key = side ? w->a : w->b;
        int col = access_level_col(sl, k, c);
        if (col < 0 || !access_key_ok(sl, lvl, k, key)) continue;
        if (col == t->ncols || col == t->ipk) return 3;
        if (w->coll) continue;
        for (size_t i = 0; i < t->keys.len; i++) {
            if (t->keys.items[i].cols[0] == col) return t->keys.items[i].n == 1 ? 2 : 1;
        }
        for (size_t i = 0; i < t->indexes.len; i++) {
            if (t->indexes.items[i].cols[0] == col) return 1;
        }
    }
    return 0;
}

/* Only columns of source k, constants and enclosing queries' columns. */
bool access_local_to(const SourceList *sl, int k, const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN) return e->depth > 0 || access_src_of_col(sl, e->col) == k;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win || e->kind == EX_MATCH) return false;
    if (!access_local_to(sl, k, e->a) || !access_local_to(sl, k, e->b) || !access_local_to(sl, k, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!access_local_to(sl, k, e->args[i])) return false;
    }
    return true;
}

/* The column of source k that e is, if it is the rowid or leads an index
 * (else -1). */
static int declared_col(const SourceList *sl, int k, const Expr *e) {
    const Table *t = sl->src[k].t;
    const int col = access_level_col(sl, k, e);
    return col >= 0 && (col == t->ncols || col == t->ipk || colidx_of(t, col)) ? col : -1;
}

/* The rowid or indexed column of source k that w bounds by constants (-1:
 * none), and from which sides. */
static int bound_col(const SourceList *sl, int k, const Expr *w, bool *lo, bool *hi) {
    const Expr *c = w->a;
    bool below = true, above = true; /* w is a lower, an upper bound */
    if (w->kind == EX_BETWEEN) {
        if (w->negated || !w->b->konst || !w->c->konst) return -1;
    } else if (w->kind == EX_BINARY && w->op >= OP_LT && w->op <= OP_GE) {
        const bool flip = access_level_col(sl, k, c) < 0;
        if (flip) c = w->b;
        if (!(flip ? w->a : w->b)->konst) return -1;
        const bool less = w->op == OP_LT || w->op == OP_LE;
        above = less != flip;
        below = !above;
    } else {
        return -1;
    }
    const int col = declared_col(sl, k, c);
    if (col < 0) return -1;
    if (lo && below) *lo = true;
    if (hi && above) *hi = true;
    return col;
}

static void find_bounds(const SourceList *sl, int k, const Expr *w, int col, bool *lo, bool *hi) {
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        find_bounds(sl, k, w->a, col, lo, hi);
        find_bounds(sl, k, w->b, col, lo, hi);
    } else if (bound_col(sl, k, w, NULL, NULL) == col) {
        bound_col(sl, k, w, lo, hi);
    }
}

/* Estimated rows of source k as the outermost loop, from its local WHERE
 * terms: rowid / unique key = constant 1, index = constant 10, rowid or
 * index between two bounds N/64, with one bound and for column = constant
 * N/4, else N (all: the whole AND chain that w is in). */
static double outer_rows(const SourceList *sl, int k, const Expr *w, const Expr *all) {
    if (!w) return EST_N;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        double a = outer_rows(sl, k, w->a, all), b = outer_rows(sl, k, w->b, all);
        return a < b ? a : b;
    }
    if (!access_local_to(sl, k, w) || w->konst) return EST_N;
    if (w->kind == EX_BINARY && w->op == OP_EQ) {
        int lvl[4] = {1, 1, 1, 1};
        lvl[k] = 1;
        int q = lookup_quality(sl, lvl, k, w); /* constants only (no other source is placed) */
        if (q >= 2) return 1;
        if (q == 1) return 10;
    }
    int col;
    if (w->kind == EX_IN && !w->negated && !w->sub && !w->coll && (col = declared_col(sl, k, w->a)) >= 0) {
        return (col == sl->src[k].t->ncols || col == sl->src[k].t->ipk ? 1.0 : 10.0) * w->nargs;
    }
    col = bound_col(sl, k, w, NULL, NULL);
    if (col >= 0) {
        bool lo = false, hi = false;
        bound_col(sl, k, w, &lo, &hi);
        find_bounds(sl, k, all, col, &lo, &hi);
        return lo && hi ? EST_N / 64.0 : EST_N / 4.0;
    }
    return w->kind == EX_BINARY && w->op == OP_EQ ? EST_N / 4.0 : EST_N;
}

/* How many AND terms of w are conditions on source k alone: each is
 * expected to drop 7% of the rows. */
static int local_terms(const SourceList *sl, int k, const Expr *w) {
    if (!w || w->konst) return 0;
    if (w->kind == EX_BINARY && w->op == OP_AND) return local_terms(sl, k, w->a) + local_terms(sl, k, w->b);
    return access_local_to(sl, k, w);
}

/* Does an equality of w tie source k to those placed before it (at least a
 * hash table can look it up)? */
static bool tied(const SourceList *sl, const int *lvl, int k, const Expr *w) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return tied(sl, lvl, k, w->a) || tied(sl, lvl, k, w->b);
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    for (int side = 0; side < 2; side++) {
        const Expr *own = side ? w->b : w->a, *key = side ? w->a : w->b;
        if (!key->konst && access_local_to(sl, k, own) && access_key_ok(sl, lvl, k, key) && join_hash_usable(own, key)) return true;
    }
    return false;
}

/* The columns of source k that w's terms `column = key` compare with what
 * is placed before it, as an automatic index of SQLite's can look them up:
 * marked in cols (NULL: not wanted); are there any? */
static bool auto_keys(const SourceList *sl, const int *lvl, int k, const Expr *w, bool *cols) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const bool a = auto_keys(sl, lvl, k, w->a, cols), b = auto_keys(sl, lvl, k, w->b, cols);
        return a || b;
    }
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    bool any = false;
    for (int side = 0; side < 2; side++) {
        const Expr *own = side ? w->b : w->a, *key = side ? w->a : w->b;
        const int c = access_level_col(sl, k, own);
        if (c < 0 || c == sl->src[k].t->ncols || c == sl->src[k].t->ipk || !access_key_ok(sl, lvl, k, key)) continue;
        if (access_conv_col(own->aff, key)) continue; /* (its values would have to be converted first) */
        if (cols) cols[c] = true;
        any = true;
    }
    return any;
}

/* ---- estimates by level ---- */

/* The conditions source s may use: number j of them (0: WHERE, then each
 * item's ON, then what access_derive made). NULL: none, or not for s. */
static const Expr *cond_for(const Scan *sc, const Expr *where, bool inner, int s, int j) {
    const bool left = !inner && sc->items[s].join == JOIN_LEFT;
    if (j == 0) return left || sc->rj ? NULL : where;
    if (j == sc->sl->n) return inner ? sc->derived : NULL;
    return inner || j == s ? sc->items[j].on : NULL;
}

typedef struct Estimate {
    double rows, cost; /* so far */
    bool autos;        /* the last level is read through an automatic index */
} Estimate;

/* Adds source s as level L (SQLite-like estimates): the rows so far times
 * its lookup cost; a level without a usable lookup is a scan (or, with an
 * equality to placed tables, an automatic index: built once). */
static void place(const Scan *sc, const int *lvl, int s, int L, const Expr *where, bool inner, Estimate *e) {
    const SourceList *sl = sc->sl;
    int q = 0, terms = 0;
    bool any = false, col = false;
    for (int j = 0; j <= sl->n; j++) {
        const Expr *w = cond_for(sc, where, inner, s, j);
        if (!w) continue;
        const int qj = lookup_quality(sl, lvl, s, w);
        if (qj > q) q = qj;
        any = any || qj > 0 || (j < sl->n && tied(sl, lvl, s, w));
        col = col || (L > 0 && auto_keys(sl, lvl, s, w, NULL));
        if (j < sl->n) terms += local_terms(sl, s, w);
    }
    e->autos = false;
    if (L == 0) {
        const Expr *w = cond_for(sc, where, inner, s, 0), *d = cond_for(sc, where, inner, s, sl->n);
        e->cost += EST_N;
        e->rows = outer_rows(sl, s, w, w);
        const double more = outer_rows(sl, s, d, d);
        if (more < e->rows) e->rows = more;
        if (terms && e->rows < EST_N) terms--; /* (counted already) */
    } else if (q >= 2) {
        e->cost += e->rows * EST_LOG;
    } else {
        e->autos = q == 0 && col && e->rows > EST_AUTO;
        e->cost += e->rows * (EST_LOG + 10);
        if (q == 0) e->cost += (double)EST_N * EST_LOG; /* automatic index */
        if (!any) e->cost += e->rows * EST_N, e->rows *= EST_N; /* every row with every row */
        else e->rows *= 10;
    }
    while (terms-- > 0) e->rows *= 0.93;
}

/* Cost of looping the sources of an inner join in order perm. */
static double perm_cost(const Scan *sc, const int *perm, int n, const Expr *where) {
    int lvl[4];
    for (int i = 0; i < n; i++) lvl[perm[i]] = n; /* not placed yet */
    Estimate e = {.rows = 1};
    for (int L = 0; L < n; L++) {
        lvl[perm[L]] = L;
        place(sc, lvl, perm[L], L, where, true, &e);
    }
    return e.cost;
}

void access_auto_levels(Scan *sc, const Expr *where, bool **keys) {
    const SourceList *sl = sc->sl;
    Arena *a = sc->ctx->arena;
    const bool inner = access_all_inner(sc, where);
    const int *lvl = sc->lvl;
    if (!lvl) {
        int *natural = arena_alloc(a, sizeof *natural * (size_t)sl->n);
        for (int k = 0; k < sl->n; k++) natural[k] = k;
        lvl = natural;
    }
    Estimate e = {.rows = 1};
    for (int L = 0; L < sl->n; L++) {
        const int s = sc->ord ? sc->ord[L] : L;
        const Source *src = &sl->src[s];
        place(sc, lvl, s, L, where, inner, &e);
        keys[s] = NULL;
        if (!e.autos || !src->used || src->lateral || sc->items[s].indexed_by || sc->items[s].join == JOIN_RIGHT || sc->items[s].join == JOIN_FULL) continue;
        keys[s] = arena_alloc(a, (size_t)src->t->ncols + 1);
        for (int j = 0; j < sl->n; j++) auto_keys(sl, lvl, s, cond_for(sc, where, inner, s, j), keys[s]);
    }
}

/* WHERE (its AND chain) compares a column of source k with = <> < <= > >=:
 * a row of NULLs for k fails it, so a LEFT JOIN of k is an inner join
 * (SQLite reduces it the same way, and may then reorder it). */
static bool null_rejecting(const SourceList *sl, int k, const Expr *w) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return null_rejecting(sl, k, w->a) || null_rejecting(sl, k, w->b);
    if (w->kind != EX_BINARY) return false;
    OpKind op = w->op;
    if (op != OP_EQ && op != OP_NE && op != OP_LT && op != OP_LE && op != OP_GT && op != OP_GE) return false;
    return access_level_col(sl, k, w->a) >= 0 || access_level_col(sl, k, w->b) >= 0;
}

/* Every source order of n ≤ 4 (identity first) into out; returns count. */
static int perms(int n, int out[][4]) {
    int c = 0, p[4] = {0, 1, 2, 3};
    for (;;) {
        memcpy(out[c++], p, sizeof p);
        int i = n - 2;
        while (i >= 0 && p[i] > p[i + 1]) i--;
        if (i < 0) return c;
        int j = n - 1;
        while (p[j] < p[i]) j--;
        int t = p[i];
        p[i] = p[j];
        p[j] = t;
        for (int a = i + 1, b = n - 1; a < b; a++, b--) t = p[a], p[a] = p[b], p[b] = t;
    }
}

bool access_all_inner(const Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    for (int j = 0; j < sl->n; j++) {
        if (sl->src[j].lateral) return false; /* it reads the items before it */
    }
    for (int j = 1; j < sl->n; j++) {
        const FromItem *it = &sc->items[j];
        bool inner = it->join == JOIN_INNER || it->join == JOIN_CROSS || (sl->n == 2 && it->join == JOIN_LEFT && null_rejecting(sl, 1, where));
        if (!inner) return false;
    }
    return true;
}

void access_plan_order(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    sc->lvl = NULL;
    int n = sl->n;
    access_terms(sc, where);
    if (!access_all_inner(sc, where)) return;
    access_derive(sc);
    if (n < 2 || n > 4) return;
    for (int j = 1; j < n; j++) {
        const FromItem *it = &sc->items[j];
        if (it->natural || (it->join == JOIN_CROSS && !it->comma)) return; /* (CROSS JOIN fixes the order) */
    }
    int all[24][4];
    int np = perms(n, all), best = 0;
    double best_cost = perm_cost(sc, all[0], n, where);
    for (int i = 1; i < np; i++) {
        double c = perm_cost(sc, all[i], n, where);
        if (c < best_cost) best_cost = c, best = i;
    }
    if (best == 0) return;
    int *lvl = arena_alloc(sc->ctx->arena, sizeof(int) * (size_t)n);
    int *ord = arena_alloc(sc->ctx->arena, sizeof(int) * (size_t)n);
    for (int L = 0; L < n; L++) {
        ord[L] = all[best][L];
        lvl[all[best][L]] = L;
    }
    sc->lvl = lvl;
    sc->ord = ord;
}
