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
#include "hashjoin.h"
#include "util.h"

#include <stdint.h>
#include <string.h>

typedef enum { LP_SCAN, LP_HASH, LP_RANGE, LP_IN, LP_INDEX, LP_ROWID } PathKind; /* later = preferred */
typedef enum { LM_ALL, LM_RANGE, LM_LIST } RoundMode;

struct LevelPath {
    PathKind kind;
    int col;                  /* LP_INDEX: column of the level's table */
    const Expr *key;          /* LP_ROWID / LP_INDEX: the other side of the = */
    bool to_num, to_text;     /* convert the key as the comparison does */
    const Expr *lo, *hi;      /* LP_RANGE: constant rowid bounds (NULL = none) */
    const Expr *in;           /* LP_IN: `col IN (constants)` on the rowid or an indexed column */
    bool lo_strict, hi_strict;
    JoinHash *hash;           /* LP_HASH */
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
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    Table *t = sl->src[k].t;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *key = side ? w->a : w->b;
        int col = access_level_col(sl, k, c);
        if (col < 0 || !key_ok(sl, k, key)) continue;
        bool rowid = col == t->ncols || col == t->ipk;
        if (w->coll && !rowid) continue; /* (indexes are in BINARY order; a rowid is no text) */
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
            /* (the outermost table by a constant: column copies find its
             * rows without sorting it, access_plan_outer) */
            if (key->konst && t->rows.len >= 2048 && colcache_on() && (plan_lvl ? plan_lvl[k] == 0 : k == 0)) continue;
            colidx_auto_add(t, col);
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

/* An equality that no index looks up: level k's side goes into a hash table
 * (hashjoin.h). With a key from earlier levels rather than a constant one. */
static void hash_term(Scan *sc, int k, const Expr *w, LevelPath *p) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        hash_term(sc, k, w->a, p);
        hash_term(sc, k, w->b, p);
        return;
    }
    if (w->kind != EX_BINARY || w->op != OP_EQ || (p->kind == LP_HASH && !p->key->konst)) return;
    for (int side = 0; side < 2; side++) {
        const Expr *own = side ? w->b : w->a, *key = side ? w->a : w->b;
        if (!access_local_to(sc->sl, k, own) || !key_ok(sc->sl, k, key) || !join_hash_usable(own, key)) continue;
        if (p->kind == LP_HASH && key->konst) continue;
        memset(p, 0, sizeof *p);
        p->kind = LP_HASH;
        p->col = access_level_col(sc->sl, k, own);
        p->key = key;
        p->hash = join_hash_new(sc->ctx->arena, own, key, w->coll);
        return;
    }
}

/* The outermost level (source k0): rowid BETWEEN c1 AND c2, rowid < c, … */
static bool range_term(const SourceList *sl, int k0, const Expr *w, LevelPath *p) {
    const Table *t = sl->src[k0].t;
    memset(p, 0, sizeof *p);
    if (w->kind == EX_BETWEEN) {
        int col = access_level_col(sl, k0, w->a);
        /* (col < 0: another table's column; ipk is -1, too, without an INTEGER PRIMARY KEY) */
        if (w->negated || col < 0 || !(col == t->ncols || col == t->ipk) || !w->b->konst || !w->c->konst) return false;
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
        if (col < 0 || !(col == t->ncols || col == t->ipk) || !k->konst) return false;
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
    if (col < 0 || !(col == t->ncols || col == t->ipk || colidx_of(t, col))) return false;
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
        find_terms(sl, k, sc->derived, p);
        if (p->kind == LP_SCAN && !outer && sl->src[k].t->rows.len >= 16 && !sl->src[k].t->gen && !sl->src[k].t->stream) {
            if (sc->lvl) {
                for (int j = 1; j < sl->n; j++) hash_term(sc, k, sc->items[j].on, p);
            } else {
                hash_term(sc, k, sc->items[k].on, p);
            }
            if ((sc->items[k].join != JOIN_LEFT || sc->lvl) && !sc->rj) hash_term(sc, k, where, p);
        }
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
    if (w->kind != EX_BINARY || w->op != OP_EQ) return 0;
    const Table *t = sl->src[k].t;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *key = side ? w->a : w->b;
        int col = access_level_col(sl, k, c);
        if (col < 0 || !key_ok(sl, k, key)) continue;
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

/* Only columns of source k and constants. */
bool access_local_to(const SourceList *sl, int k, const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN) return e->depth == 0 && access_src_of_col(sl, e->col) == k;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win || e->kind == EX_MATCH) return false;
    if (!access_local_to(sl, k, e->a) || !access_local_to(sl, k, e->b) || !access_local_to(sl, k, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!access_local_to(sl, k, e->args[i])) return false;
    }
    return true;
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
    const Table *t = sl->src[k].t;
    const int col = access_level_col(sl, k, c);
    if (col < 0 || !(col == t->ncols || col == t->ipk || colidx_of(t, col))) return -1;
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
        const int *saved = plan_lvl;
        plan_lvl = lvl; /* constants only (no other source is placed) */
        int q = lookup_quality(sl, k, w);
        plan_lvl = saved;
        if (q >= 2) return 1;
        if (q == 1) return 10;
    }
    LevelPath p;
    if (in_list_term(sl, k, w, &p)) return (p.col == sl->src[k].t->ncols || p.col == sl->src[k].t->ipk ? 1.0 : 10.0) * w->nargs;
    const int col = bound_col(sl, k, w, NULL, NULL);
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
static bool tied(const SourceList *sl, int k, const Expr *w) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return tied(sl, k, w->a) || tied(sl, k, w->b);
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    for (int side = 0; side < 2; side++) {
        const Expr *own = side ? w->b : w->a, *key = side ? w->a : w->b;
        if (!key->konst && access_local_to(sl, k, own) && key_ok(sl, k, key) && join_hash_usable(own, key)) return true;
    }
    return false;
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
        const int qd = lookup_quality(sl, s, sc->derived);
        if (qd > q) q = qd;
        bool any = q > 0 || tied(sl, s, where);
        for (int j = 1; j < n && !any; j++) any = tied(sl, s, sc->items[j].on);
        plan_lvl = saved;
        int terms = local_terms(sl, s, where);
        for (int j = 1; j < n; j++) terms += local_terms(sl, s, sc->items[j].on);
        if (L == 0) {
            cost += EST_N;
            rows = outer_rows(sl, s, where, where);
            const double more = outer_rows(sl, s, sc->derived, sc->derived);
            if (more < rows) rows = more;
            if (terms && rows < EST_N) terms--; /* (counted already) */
        } else if (q >= 2) {
            cost += rows * EST_LOG;
        } else {
            cost += rows * (EST_LOG + 10);
            if (q == 0) cost += (double)EST_N * EST_LOG; /* automatic index */
            if (!any) cost += rows * EST_N, rows *= EST_N; /* every row with every row */
            else rows *= 10;
        }
        while (terms-- > 0) rows *= 0.93;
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
    if (!access_all_inner(sc, where)) return;
    access_derive(sc, where);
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
    if (sc->outer && sc->outer->narrowed && k == (sc->ord ? sc->ord[0] : 0)) return false;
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
    if (p->kind == LP_HASH) {
        if (join_hash_rows(sc, k, p->hash, &p->list, &p->n)) p->mode = LM_LIST;
        return;
    }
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
        } else if (level == 0 && sc->outer && sc->outer->narrowed) {
            continue; /* (scan_narrow said how) */
        } else if (!p || p->kind == LP_SCAN) {
            plan_note(sc->ctx->db, "%sSCAN %s", outer, src->name);
        } else if (p->kind == LP_ROWID) {
            plan_note(sc->ctx->db, "%sSEARCH %s USING INTEGER PRIMARY KEY (rowid=?)", outer, src->name);
        } else if (p->kind == LP_HASH) {
            const char *own = p->col < 0 ? "expression" : p->col == src->t->ncols ? "rowid" : src->t->cols[p->col].name;
            plan_note(sc->ctx->db, "%sSEARCH %s USING AUTOMATIC HASH INDEX (%s=?)", outer, src->name, own);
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
