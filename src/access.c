/* Access paths of joins: how each level of a nested-loop join finds its
 * rows (see exec_int.h). Per level, the best AND-term of its ON (and of
 * WHERE, unless the level is a LEFT JOIN) is used:
 *   rowid / INTEGER PRIMARY KEY = key   → binary search (rows in rowid order)
 *   indexed column = key                → column index (colindex.h)
 *   level 0 only: rowid range with constant bounds (BETWEEN, <, <=, >, >=)
 * where key is a constant, an outer query's column, or a column of an
 * earlier level. The key is evaluated each time the level restarts and
 * converted as SQLite's comparison affinity converts it. ON and WHERE are
 * still applied to every row, so a path only skips rows that cannot
 * match; when a path can't be used this round, the level is scanned. */
#include "colcache.h"
#include "colindex.h"
#include "exec_int.h"
#include "util.h"

#include <stdint.h>
#include <string.h>

typedef enum { LP_SCAN, LP_RANGE, LP_IN, LP_INDEX, LP_ROWID } PathKind; /* later = preferred */
typedef enum { LM_ALL, LM_RANGE, LM_LIST } RoundMode;

struct LevelPath {
    PathKind kind;
    int col;                  /* LP_INDEX: column of the level's table */
    const Expr *key;          /* LP_ROWID / LP_INDEX: the other side of the = */
    bool to_num, to_text;     /* convert the key as the comparison does */
    const Expr *lo, *hi;      /* LP_RANGE: constant rowid bounds (NULL = none) */
    const Expr *in;           /* LP_IN: `col IN (constants)` on the rowid or an indexed column */
    bool lo_strict, hi_strict;
    /* candidates of the level's current round */
    RoundMode mode;
    size_t from, to;          /* LM_RANGE: row positions [from, to) */
    const uint32_t *list;     /* LM_LIST: n row positions */
    size_t n;
};

static bool num_aff(int a) {
    return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL;
}

/* Affinity of an expression for comparisons (-1 = none), as eval.c. */
static int expr_aff(const Expr *e) {
    if (e->kind == EX_COLUMN) return e->aff;
    if (e->kind == EX_CAST) return e->cast_aff;
    return -1;
}

/* Which column of level k e is: 0..ncols-1, ncols for the rowid, -1 if
 * e is not a column of level k. */
int access_level_col(const SourceList *sl, int k, const Expr *e) {
    if (e->kind != EX_COLUMN || e->depth != 0) return -1;
    const Source *s = &sl->src[k];
    if (e->col < s->base || e->col > s->base + s->t->ncols) return -1;
    return e->col - s->base;
}

/* Loop level of each source while a join is planned (NULL: FROM order;
 * see access_plan_order). Planning runs on one thread. */
static _Thread_local const int *plan_lvl;

/* The source a wide-row column belongs to (its rowid slot included). */
int access_src_of_col(const SourceList *sl, int col) {
    for (int s = 0; s < sl->n; s++) {
        if (col >= sl->src[s].base && col <= sl->src[s].base + sl->src[s].t->ncols) return s;
    }
    return -1;
}

/* A key for level k: fixed while the level runs: a constant, an outer
 * query's column, a column of an earlier level, or an expression of
 * those (b.k = a.k + 1) without subqueries, aggregates or windows. */
static bool key_ok(const SourceList *sl, int k, const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN && plan_lvl && e->depth == 0) {
        int s = access_src_of_col(sl, e->col);
        return s >= 0 && plan_lvl[s] < plan_lvl[k];
    }
    if (e->kind == EX_COLUMN) return e->depth > 0 || (e->col >= 0 && e->col < sl->src[k].base);
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win || e->kind == EX_MATCH ||
        e->kind == EX_FTS_AUX || e->kind == EX_STAR)
        return false;
    if (e->kind == EX_FUNC && !e->fdef) return false; /* aggregates and the like */
    if (!key_ok(sl, k, e->a) || !key_ok(sl, k, e->b) || !key_ok(sl, k, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!key_ok(sl, k, e->args[i])) return false;
    }
    return true;
}

/* An index lookup on col of a statement temp table (SQLite builds such
 * automatic indexes for joins on views and subqueries); the plain index
 * is added on first use. When the comparison would convert the column
 * side (conv, under key affinity key_aff), raw-value lookups find the same
 * rows only if no stored value changes: no TEXT under a numeric key, no
 * numbers under a TEXT key. */
static bool auto_index_add(Table *t, int col, int key_aff, bool conv) {
    if (!t->auto_index) return false;
    for (size_t i = 0; conv && i < t->rows.len; i++) {
        ValueType ty = t->rows.items[i]->vals[col].type;
        if (num_aff(key_aff) && ty == VT_TEXT) return false;
        if (key_aff == AFF_TEXT && (ty == VT_INT || ty == VT_REAL)) return false;
    }
    if (colidx_covers(t, col)) return true;
    TableKey k = {.cols = xmalloc(sizeof(int)), .n = 1}; /* automatic: never listed */
    k.cols[0] = col;
    vec_push(&t->indexes, k);
    return true;
}

static bool eq_term(const SourceList *sl, int k, const Expr *w, LevelPath *p) {
    if (w->kind != EX_BINARY || w->op != OP_EQ || w->coll) return false;
    Table *t = sl->src[k].t;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *key = side ? w->a : w->b;
        int col = access_level_col(sl, k, c);
        if (col < 0 || !key_ok(sl, k, key)) continue;
        bool rowid = col == t->ncols || col == t->ipk;
        int fa = rowid ? AFF_INTEGER : c->aff, fb = expr_aff(key);
        /* the comparison would convert the column side */
        bool conv = (num_aff(fb) && !num_aff(fa)) || (fa == -1 && fb == AFF_TEXT);
        if (!rowid && t->auto_index) {
            if (!auto_index_add(t, col, fb, conv)) continue;
        } else if (conv) {
            continue;
        } else if (!rowid && !colidx_covers(t, col)) {
            /* a stored table without an index on col: an automatic one
             * (SQLite builds a transient automatic index here); it is
             * sorted the second time a lookup wants it */
            if (t->rows.len < 256) continue;
            TableKey ak = {.cols = xmalloc(sizeof(int)), .n = 1}; /* automatic: never listed */
            ak.cols[0] = col;
            vec_push(&t->auto_keys, ak);
        }
        memset(p, 0, sizeof *p);
        p->kind = rowid ? LP_ROWID : LP_INDEX;
        p->col = col;
        p->key = key;
        p->to_num = num_aff(fa) && !num_aff(fb);
        p->to_text = fa == AFF_TEXT && fb == -1;
        return true;
    }
    return false;
}

/* The outermost level (source k0): rowid BETWEEN c1 AND c2, rowid < c, … */
static bool range_term(const SourceList *sl, int k0, const Expr *w, LevelPath *p) {
    const Table *t = sl->src[k0].t;
    memset(p, 0, sizeof *p);
    if (w->kind == EX_BETWEEN) {
        int col = access_level_col(sl, k0, w->a);
        if (w->negated || !(col == t->ncols || col == t->ipk) || !w->b->konst || !w->c->konst) return false;
        p->lo = w->b;
        p->hi = w->c;
    } else if (w->kind == EX_BINARY && w->op >= OP_LT && w->op <= OP_GE) {
        OpKind op = w->op;
        const Expr *c = w->a, *k = w->b; /* (k: the constant side) */
        if (access_level_col(sl, k0, c) < 0) { /* c op k with the column on the right: flip */
            c = w->b;
            k = w->a;
            op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : OP_LE;
        }
        int col = access_level_col(sl, k0, c);
        if (!(col == t->ncols || col == t->ipk) || !k->konst) return false;
        if (op == OP_LT || op == OP_LE) p->hi = k, p->hi_strict = op == OP_LT;
        else p->lo = k, p->lo_strict = op == OP_GT;
    } else {
        return false;
    }
    p->kind = LP_RANGE;
    return true;
}

/* The outermost level (source k0): `col IN (constant, …)` on its rowid or
 * an indexed column. */
static bool in_list_term(const SourceList *sl, int k0, const Expr *w, LevelPath *p) {
    if (w->kind != EX_IN || w->negated || w->sub || w->nargs < 1) return false;
    const Table *t = sl->src[k0].t;
    int col = access_level_col(sl, k0, w->a);
    if (col < 0 || !(col == t->ncols || col == t->ipk || colidx_covers(t, col))) return false;
    for (int i = 0; i < w->nargs; i++) {
        if (!w->args[i]->konst) return false;
    }
    memset(p, 0, sizeof *p);
    p->kind = LP_IN;
    p->col = col;
    p->in = w;
    return true;
}

static int cmp_val(const void *a, const void *b) { return value_compare(*(const Value *)a, *(const Value *)b); }

static bool eval_quiet(EvalCtx *ctx, const Expr *e, Value *v);

/* LP_IN: the positions of the listed keys' rows, keys sorted, each once
 * (as SQLite walks a sorted IN list); values converted by the column's
 * affinity as the comparison converts them. False: scan instead. */
static bool in_list_rows(Scan *sc, int k, LevelPath *p) {
    Table *t = sc->sl->src[k].t;
    EvalCtx *ctx = sc->ctx;
    const Expr *w = p->in;
    bool rowid = p->col == t->ncols || p->col == t->ipk;
    if (rowid && !colidx_rowid_ordered(t)) return false;
    Value *v = arena_alloc(ctx->arena, sizeof(Value) * (size_t)w->nargs);
    int n = 0;
    for (int i = 0; i < w->nargs; i++) {
        Value x;
        if (!eval_quiet(ctx, w->args[i], &x)) return false;
        if (x.type == VT_NULL) continue;
        int aff = rowid ? AFF_INTEGER : w->a->aff; /* as eval_in and scan.c narrow_by_in */
        if (num_aff(aff)) x = apply_affinity(ctx->arena, x, AFF_NUMERIC);
        else if (aff == AFF_TEXT) x = apply_affinity(ctx->arena, x, AFF_TEXT);
        if (rowid && x.type != VT_INT) continue; /* (a REAL like 2.5 matches no rowid) */
        v[n++] = x;
    }
    qsort(v, (size_t)n, sizeof *v, cmp_val);
    size_t cap = 16, len = 0;
    uint32_t *pos = arena_alloc_raw(ctx->arena, sizeof *pos * cap);
    for (int i = 0; i < n; i++) {
        if (i && value_compare(v[i], v[i - 1]) == 0) continue;
        const uint32_t *run = NULL;
        size_t m = 0, from, to;
        uint32_t one;
        if (rowid) {
            if (!colidx_rowid_span(t, &v[i], false, &v[i], false, &from, &to)) return false;
            if (to > from) one = (uint32_t)from, run = &one, m = 1;
        } else if (!colidx_equal(t, p->col, v[i], ctx->arena, &run, &m)) {
            return false;
        }
        if (len + m > cap) {
            size_t nc = (len + m) * 2;
            pos = arena_realloc(ctx->arena, pos, sizeof *pos * cap, sizeof *pos * nc);
            cap = nc;
        }
        if (m) memcpy(pos + len, run, sizeof *pos * m);
        len += m;
    }
    p->list = pos;
    p->n = len;
    return true;
}

/* Keeps in *best the most selective usable term of the AND chain w. */
static void find_terms(const SourceList *sl, int k, const Expr *w, LevelPath *best) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        find_terms(sl, k, w->a, best);
        find_terms(sl, k, w->b, best);
        return;
    }
    LevelPath p;
    bool first = plan_lvl ? plan_lvl[k] == 0 : k == 0;
    if (eq_term(sl, k, w, &p) && p.kind > best->kind) *best = p;
    else if (first && in_list_term(sl, k, w, &p) && p.kind > best->kind) *best = p;
    else if (first && range_term(sl, k, w, &p) && p.kind > best->kind) *best = p;
}

void access_plan_join(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    LevelPath *paths = arena_alloc(sc->ctx->arena, sizeof(LevelPath) * (size_t)sl->n);
    bool any = false;
    plan_lvl = sc->lvl;
    for (int k = 0; k < sl->n; k++) {
        LevelPath *p = &paths[k];
        p->kind = LP_SCAN;
        /* a small table: scanned when it is the outer loop (its order as
         * before), looked up when inner (a scan per outer row costs its
         * size in ON tests; rows change for lateral ones) */
        const bool outer = sc->lvl ? sc->lvl[k] == 0 : k == 0;
        if (sl->src[k].t->rows.len < (outer ? 16u : 4u) || sl->src[k].lateral) continue;
        if (sc->lvl) { /* reordered inner join: every ON is a WHERE term */
            for (int j = 1; j < sl->n; j++) find_terms(sl, k, sc->items[j].on, p);
        } else if (k > 0) {
            find_terms(sl, k, sc->items[k].on, p);
        }
        if ((sc->items[k].join != JOIN_LEFT || sc->lvl) && !sc->rj) find_terms(sl, k, where, p); /* (RIGHT / FULL: every row is wanted) */
        any = any || p->kind != LP_SCAN;
    }
    plan_lvl = NULL;
    sc->paths = any ? paths : NULL;
}

/* ---- loop order of a two-table inner join ----
 * SQLite's planner (no statistics: every table ~2^20 rows) puts inside
 * the table the other can look up best; a local WHERE term on a table
 * makes it a cheaper outer loop. Scored the same way, so that rows come
 * out in SQLite's order when nothing else orders them. */
enum { EST_N = 1 << 20, EST_LOG = 20 };

/* How well level k (inner) can be looked up through w's `col = key`
 * terms with the other table outer: 3 rowid, 2 unique key, 1 index. */
static int lookup_quality(const SourceList *sl, int k, const Expr *w) {
    if (!w) return 0;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        int a = lookup_quality(sl, k, w->a), b = lookup_quality(sl, k, w->b);
        return a > b ? a : b;
    }
    if (w->kind != EX_BINARY || w->op != OP_EQ || w->coll) return 0;
    const Table *t = sl->src[k].t;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *key = side ? w->a : w->b;
        int col = access_level_col(sl, k, c);
        if (col < 0 || !key_ok(sl, k, key)) continue;
        if (col == t->ncols || col == t->ipk) return 3;
        for (size_t i = 0; i < t->keys.len; i++) {
            if (t->keys.items[i].cols[0] == col) return t->keys.items[i].n == 1 ? 2 : 1;
        }
        for (size_t i = 0; i < t->indexes.len; i++) {
            if (t->indexes.items[i].cols[0] == col) return 1;
        }
    }
    return 0;
}

/* Only columns of source k and constants. */
static bool local_to(const SourceList *sl, int k, const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN) return e->depth == 0 && access_src_of_col(sl, e->col) == k;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win || e->kind == EX_MATCH) return false;
    if (!local_to(sl, k, e->a) || !local_to(sl, k, e->b) || !local_to(sl, k, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!local_to(sl, k, e->args[i])) return false;
    }
    return true;
}

/* Estimated rows of source k as the outermost loop, from its local WHERE
 * terms: rowid / unique key = constant 1, index = constant 10, a rowid
 * range N/64, any other local term N/4, none N. */
static double outer_rows(const SourceList *sl, int k, const Expr *w) {
    if (!w) return EST_N;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        double a = outer_rows(sl, k, w->a), b = outer_rows(sl, k, w->b);
        return a < b ? a : b;
    }
    if (!local_to(sl, k, w) || w->konst) return EST_N;
    if (w->kind == EX_BINARY && w->op == OP_EQ) {
        int lvl[4] = {1, 1, 1, 1};
        lvl[k] = 1;
        const int *saved = plan_lvl;
        plan_lvl = lvl; /* constants only (no other source is placed) */
        int q = lookup_quality(sl, k, w);
        plan_lvl = saved;
        if (q >= 2) return 1;
        if (q == 1) return 10;
    }
    LevelPath p;
    if (in_list_term(sl, k, w, &p)) return 10.0 * w->nargs;
    if (range_term(sl, k, w, &p)) return EST_N / 64.0;
    return EST_N / 4.0;
}

/* Cost of looping the sources in order perm (SQLite-like estimates): per
 * level, the rows so far times its lookup cost; a level without a
 * usable lookup is a scan (or, with an equality to placed tables, an
 * automatic index: built once). */
static double perm_cost(Scan *sc, const int *perm, int n, const Expr *where) {
    const SourceList *sl = sc->sl;
    int lvl[4];
    for (int i = 0; i < n; i++) lvl[perm[i]] = n; /* not placed yet */
    double rows = 1, cost = 0;
    const int *saved = plan_lvl;
    for (int L = 0; L < n; L++) {
        int s = perm[L];
        lvl[s] = L;
        plan_lvl = lvl;
        int q = lookup_quality(sl, s, where);
        for (int j = 1; j < n; j++) {
            int qj = lookup_quality(sl, s, sc->items[j].on);
            if (qj > q) q = qj;
        }
        plan_lvl = saved;
        if (L == 0) {
            cost += EST_N;
            rows = outer_rows(sl, s, where);
        } else if (q >= 2) {
            cost += rows * EST_LOG;
        } else {
            cost += rows * (EST_LOG + 10);
            if (q == 0) cost += (double)EST_N * EST_LOG; /* automatic index */
            rows *= 10;
        }
    }
    return cost;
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

void access_plan_order(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    sc->lvl = NULL;
    int n = sl->n;
    if (n < 2 || n > 4) return;
    for (int j = 0; j < n; j++) {
        if (sl->src[j].lateral) return; /* it reads the items before it */
    }
    for (int j = 1; j < n; j++) {
        const FromItem *it = &sc->items[j];
        bool inner = it->join == JOIN_INNER || (it->join == JOIN_CROSS && it->comma) ||
                     (n == 2 && it->join == JOIN_LEFT && null_rejecting(sl, 1, where));
        if (!inner || it->natural) return;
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

/* Evaluates e; false (and no error reported) if it fails. */
static bool eval_quiet(EvalCtx *ctx, const Expr *e, Value *v) {
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, e, v);
    ctx->err = saved;
    return ok;
}

static bool range_bound(EvalCtx *ctx, const Expr *e, Value *v) {
    if (!eval_quiet(ctx, e, v)) return false;
    if (!num_aff(expr_aff(e))) *v = apply_affinity(ctx->arena, *v, AFF_NUMERIC);
    return true;
}

bool access_level_scans(const Scan *sc, int k) {
    return !sc->paths || sc->paths[k].kind == LP_SCAN;
}

void access_level_start(Scan *sc, int k) {
    LevelPath *p = &sc->paths[k];
    Table *t = sc->sl->src[k].t;
    EvalCtx *ctx = sc->ctx;
    p->mode = LM_ALL;
    if (p->kind == LP_RANGE) {
        Value lo, hi;
        if ((p->lo && !range_bound(ctx, p->lo, &lo)) || (p->hi && !range_bound(ctx, p->hi, &hi))) return;
        if (colidx_rowid_span(t, p->lo ? &lo : NULL, p->lo_strict, p->hi ? &hi : NULL, p->hi_strict, &p->from,
                              &p->to)) {
            p->mode = LM_RANGE;
        }
        return;
    }
    if (p->kind == LP_SCAN) return;
    if (p->kind == LP_IN) {
        if (in_list_rows(sc, k, p)) p->mode = LM_LIST;
        return;
    }
    Value key;
    if (!eval_quiet(ctx, p->key, &key)) return; /* ON / WHERE reports it */
    if (p->to_num) key = apply_affinity(ctx->arena, key, AFF_NUMERIC);
    else if (p->to_text) key = apply_affinity(ctx->arena, key, AFF_TEXT);
    if (p->kind == LP_ROWID) {
        if (colidx_rowid_span(t, &key, false, &key, false, &p->from, &p->to)) p->mode = LM_RANGE;
    } else if (colidx_equal(t, p->col, key, ctx->arena, &p->list, &p->n)) {
        p->mode = LM_LIST;
    }
}

const Row *access_level_next(Scan *sc, int k) {
    const LevelPath *p = &sc->paths[k];
    const Table *t = sc->sl->src[k].t;
    size_t i = (size_t)++sc->pos[k];
    if (p->mode == LM_LIST) {
        if (i >= p->n) return NULL;
        if (i + 8 < p->n) { /* (rows are spread over memory) */
            __builtin_prefetch(&t->rows.items[p->list[i + 8]]);
            if (p->list[i + 4] < t->rows.len) __builtin_prefetch(t->rows.items[p->list[i + 4]]);
        }
        i = p->list[i];
    } else if (p->mode == LM_RANGE) {
        i += p->from;
        if (i >= p->to) return NULL;
    }
    return i < t->rows.len ? t->rows.items[i] : NULL;
}

/* ---- semi-join filter on level 0 (access_plan_semi) ----
 * A level-0 row passes when, for some part, its column col0 holds a value
 * that the part's level holds in its ON column. Used only when that
 * equality is plain numeric equality: col0 has numeric affinity (so
 * `colk = col0` converts nothing that is a number, and a TEXT value in
 * col0 never equals a number) and every value of the level's column is
 * INTEGER, REAL or NULL. Numbers hash by value: integral reals as their
 * integer, so 5 and 5.0 meet. */

typedef struct SemiPart {
    int col0;          /* level-0 column, -1 = rowid */
    uint64_t *keys;    /* open addressing, mask + 1 slots */
    uint8_t *tag;      /* 0 empty, 1 integer key, 2 bits of a non-integral real */
    size_t mask;
} SemiPart;

struct SemiFilter {
    SemiPart *parts;
    int n;
};

typedef VEC(SemiPart) SemiParts;

/* The hashed form of a number: false for anything else (never equal). */
static bool semi_key(Value v, uint64_t *key, uint8_t *tag) {
    if (v.type == VT_INT) {
        *key = (uint64_t)v.u.i;
        *tag = 1;
        return true;
    }
    if (v.type != VT_REAL) return false;
    double r = v.u.r;
    if (r >= -9223372036854775808.0 && r < 9223372036854775808.0) {
        int64_t i = (int64_t)r;
        if ((double)i == r) {
            *key = (uint64_t)i;
            *tag = 1;
            return true;
        }
    }
    memcpy(key, &r, sizeof r);
    *tag = 2;
    return true;
}

static size_t semi_slot(const SemiPart *p, uint64_t key, uint8_t tag) {
    return (size_t)(((key ^ tag) * 0x9E3779B97F4A7C15ull) >> 17) & p->mask;
}

static bool semi_has(const SemiPart *p, uint64_t key, uint8_t tag) {
    for (size_t i = semi_slot(p, key, tag); p->tag[i]; i = (i + 1) & p->mask) {
        if (p->keys[i] == key && p->tag[i] == tag) return true;
    }
    return false;
}

static void semi_add(SemiPart *p, uint64_t key, uint8_t tag) {
    size_t i = semi_slot(p, key, tag);
    for (; p->tag[i]; i = (i + 1) & p->mask) {
        if (p->keys[i] == key && p->tag[i] == tag) return;
    }
    p->keys[i] = key;
    p->tag[i] = tag;
}

static Value row_col(const Row *r, const Table *t, int c) {
    return c == t->ncols ? v_int(r->rowid) : r->vals[c];
}

/* Column c (rowid = ncols) of level k for an `IS NOT NULL` operand. */
static int notnull_level(const SourceList *sl, const Expr *e) {
    if (e->kind != EX_BINARY || e->op != OP_ISNOT || e->b->kind != EX_LITERAL || e->b->lit.type != VT_NULL) return -1;
    for (int k = 1; k < sl->n; k++) {
        if (access_level_col(sl, k, e->a) >= 0) return k;
    }
    return -1;
}

static bool numeric_col0(const SourceList *sl, const Expr *e, int c0) {
    const Table *t = sl->src[0].t;
    return c0 == t->ncols || c0 == t->ipk || num_aff(e->aff);
}

/* The part for level k: an AND-term `colk = col0` of its ON. */
static bool semi_part(Scan *sc, int k, const Expr *on, SemiPart *out) {
    if (!on) return false;
    if (on->kind == EX_BINARY && on->op == OP_AND) {
        return semi_part(sc, k, on->a, out) || semi_part(sc, k, on->b, out);
    }
    if (on->kind != EX_BINARY || on->op != OP_EQ || on->coll) return false;
    const SourceList *sl = sc->sl;
    for (int side = 0; side < 2; side++) {
        const Expr *ek = side ? on->b : on->a, *e0 = side ? on->a : on->b;
        int ck = access_level_col(sl, k, ek), c0 = access_level_col(sl, 0, e0);
        if (ck < 0 || c0 < 0 || !numeric_col0(sl, e0, c0)) continue;
        const Table *t = sl->src[k].t;
        size_t cap = 16;
        while (cap < t->rows.len * 2 + 2) cap *= 2;
        SemiPart p = {c0 == sl->src[0].t->ncols ? -1 : c0, arena_alloc_raw(sc->ctx->arena, cap * sizeof(uint64_t)), arena_alloc(sc->ctx->arena, cap),
                      cap - 1};
        for (size_t i = 0; i < t->rows.len; i++) {
            Value v = row_col(t->rows.items[i], t, ck);
            uint64_t key;
            uint8_t tag;
            if (v.type == VT_NULL) continue;
            if (!semi_key(v, &key, &tag)) return false; /* not only numbers */
            semi_add(&p, key, tag);
        }
        *out = p;
        return true;
    }
    return false;
}

/* Adds a part per disjunct of the OR chain w; false if one is unusable. */
static bool semi_or(Scan *sc, const Expr *w, SemiParts *parts) {
    if (w->kind == EX_BINARY && w->op == OP_OR) return semi_or(sc, w->a, parts) && semi_or(sc, w->b, parts);
    int k = notnull_level(sc->sl, w);
    SemiPart p;
    if (k < 0 || !semi_part(sc, k, sc->items[k].on, &p)) return false;
    vec_push(parts, p);
    return true;
}

/* The first AND-term of w that gives a filter. */
static bool semi_terms(Scan *sc, const Expr *w, SemiParts *parts) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return semi_terms(sc, w->a, parts) || semi_terms(sc, w->b, parts);
    parts->len = 0;
    return semi_or(sc, w, parts) && parts->len;
}

static int cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

/* semi_list for few keys on columns of ascending integers (ids, as
 * often): each key is a binary search in the column's copy. */
static bool semi_sorted(Scan *sc, const struct SemiFilter *f, ColView *v) {
    Table *t = sc->sl->src[0].t;
    size_t keys = 0;
    for (int i = 0; i < f->n; i++) {
        for (size_t j = 0; j <= f->parts[i].mask; j++) keys += f->parts[i].tag[j] != 0;
    }
    if (keys * 32 > t->rows.len) return false;
    for (int i = 0; i < f->n; i++) {
        if (!colcache_view_sorted(t, f->parts[i].col0, &v[i])) return false;
    }
    VEC(uint32_t) at = {0};
    for (int i = 0; i < f->n; i++) {
        const SemiPart *p = &f->parts[i];
        for (size_t j = 0; j <= p->mask; j++) {
            if (p->tag[j] != 1) continue; /* (a non-integral real equals no integer) */
            const int64_t key = (int64_t)p->keys[j];
            size_t lo = 0, hi = v[i].n;
            while (lo < hi) {
                size_t mid = lo + (hi - lo) / 2;
                if (v[i].iv[mid] < key) lo = mid + 1;
                else hi = mid;
            }
            for (; lo < v[i].n && v[i].iv[lo] == key; lo++) vec_push(&at, (uint32_t)lo);
        }
    }
    qsort(at.items, at.len, sizeof *at.items, cmp_u32); /* (level 0 walks them in row order) */
    uint32_t *ix = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * (at.len + 1));
    size_t m = 0;
    for (size_t k = 0; k < at.len; k++) {
        if (!m || ix[m - 1] != at.items[k]) ix[m++] = at.items[k];
    }
    vec_free(&at);
    sc->semi_ix = ix;
    sc->semi_n = m;
    return true;
}

/* filter_scan columns: when level 0 scans all rows and every part keys
 * on a column, the rows that pass are found in the columns' contiguous
 * copies (colcache.h) and level 0 walks only those (sc->semi_ix). */
static bool semi_list(Scan *sc, const struct SemiFilter *f) {
    Table *t = sc->sl->src[0].t;
    if (!colcache_on() || !access_level_scans(sc, 0) || f->n > 8) return false;
    for (int i = 0; i < f->n; i++) {
        if (f->parts[i].col0 < 0) return false;
    }
    ColView v[8];
    if (semi_sorted(sc, f, v)) return true;
    for (int i = 0; i < f->n; i++) {
        if (!colcache_view(t, f->parts[i].col0, &v[i])) return false;
    }
    size_t n = t->rows.len, m = 0;
    uint32_t *ix = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * (n + 1));
    /* the parts' integer keys as an 8192-bit filter (1 KB, in L1): most
     * rows fail it with one bit test, before any hash probe */
    uint64_t bloom[128] = {0};
    for (int i = 0; i < f->n; i++) {
        const SemiPart *p = &f->parts[i];
        for (size_t j = 0; j <= p->mask; j++) {
            if (p->tag[j] != 1) continue;
            uint64_t h = (p->keys[j] * 0x9E3779B97F4A7C15ull) >> 51;
            bloom[h >> 6] |= 1ull << (h & 63);
        }
    }
    for (size_t r = 0; r < n; r++) {
        for (int i = 0; i < f->n; i++) {
            uint8_t k = v[i].kind[r];
            if (k == 1) {
                uint64_t h = ((uint64_t)v[i].iv[r] * 0x9E3779B97F4A7C15ull) >> 51;
                if (!((bloom[h >> 6] >> (h & 63)) & 1)) continue;
            }
            if (k != 1 && k != 2) continue;
            Value x;
            if (k == 1) {
                x = v_int(v[i].iv[r]);
            } else {
                double d;
                memcpy(&d, &v[i].iv[r], sizeof d);
                x = v_real(d);
            }
            uint64_t key;
            uint8_t tag;
            if (semi_key(x, &key, &tag) && semi_has(&f->parts[i], key, tag)) {
                ix[m++] = (uint32_t)r;
                break;
            }
        }
    }
    sc->semi_ix = ix;
    sc->semi_n = m;
    return true;
}

void access_plan_semi(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    sc->semi = NULL;
    sc->semi_ix = NULL;
    sc->semi_n = 0;
    if (sc->ord || sc->rj) return; /* level 0 is not the first table; RIGHT / FULL: every row is wanted */
    if (sl->n < 2 || sl->src[0].t->rows.len < 256) return;
    if (!where) return;
    size_t others = 0;
    for (int k = 1; k < sl->n; k++) others += sl->src[k].t->rows.len;
    if (others * 4 > sl->src[0].t->rows.len) return; /* sets cost more than they save */
    SemiParts parts = {0};
    if (semi_terms(sc, where, &parts)) {
        struct SemiFilter *f = arena_alloc(sc->ctx->arena, sizeof *f);
        f->n = (int)parts.len;
        f->parts = arena_alloc(sc->ctx->arena, sizeof(SemiPart) * parts.len);
        memcpy(f->parts, parts.items, sizeof(SemiPart) * parts.len);
        sc->semi = f;
        bool listed = semi_list(sc, f);
        plan_note(sc->ctx->db, "SEMI-JOIN FILTER ON %s (rows of the other tables' join keys%s)", sl->src[0].name,
                  listed ? ", from column copies" : "");
    }
    vec_free(&parts);
}

void access_plan_note(Scan *sc) {
    const SourceList *sl = sc->sl;
    for (int level = 0; level < sl->n; level++) {
        int k = sc->ord ? sc->ord[level] : level;
        const Source *src = &sl->src[k];
        const LevelPath *p = sc->paths ? &sc->paths[k] : NULL;
        const char *outer = sc->items[k].join == JOIN_LEFT ? "LEFT-JOIN " : "";
        if (k == sc->cover_src) {
            char ix[160];
            colidx_describe(src->t, sc->order_col, ix, sizeof ix);
            plan_note(sc->ctx->db, "SCAN %s USING COVERING %s", src->name, ix);
        } else if (!p || p->kind == LP_SCAN) {
            plan_note(sc->ctx->db, "%sSCAN %s", outer, src->name);
        } else if (p->kind == LP_ROWID) {
            plan_note(sc->ctx->db, "%sSEARCH %s USING INTEGER PRIMARY KEY (rowid=?)", outer, src->name);
        } else if (p->kind == LP_IN) {
            char ix[160] = "INTEGER PRIMARY KEY";
            if (!(p->col == src->t->ncols || p->col == src->t->ipk)) colidx_describe(src->t, p->col, ix, sizeof ix);
            plan_note(sc->ctx->db, "%sSEARCH %s USING %s (%s=?) FOR IN-LIST", outer, src->name, ix,
                      p->col == src->t->ncols ? "rowid" : src->t->cols[p->col].name);
        } else if (p->kind == LP_RANGE) {
            plan_note(sc->ctx->db, "%sSEARCH %s USING INTEGER PRIMARY KEY (rowid%s)", outer, src->name,
                      p->lo && p->hi ? ">? AND rowid<?" : p->lo ? ">?" : "<?");
        } else {
            char ix[160];
            colidx_describe(src->t, p->col, ix, sizeof ix);
            plan_note(sc->ctx->db, "%sSEARCH %s USING %s (%s=?)", outer, src->name, ix, src->t->cols[p->col].name);
        }
    }
}

bool access_semi_pass(const struct SemiFilter *f, const Row *r) {
    for (int i = 0; i < f->n; i++) {
        const SemiPart *p = &f->parts[i];
        Value v = p->col0 < 0 ? v_int(r->rowid) : r->vals[p->col0];
        uint64_t key;
        uint8_t tag;
        if (semi_key(v, &key, &tag) && semi_has(p, key, tag)) return true;
    }
    return false;
}
