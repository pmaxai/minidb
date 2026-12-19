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
#include "colindex.h"
#include "exec_int.h"
#include "util.h"

#include <stdint.h>
#include <string.h>

typedef enum { LP_SCAN, LP_RANGE, LP_INDEX, LP_ROWID } PathKind; /* later = preferred */
typedef enum { LM_ALL, LM_RANGE, LM_LIST } RoundMode;

struct LevelPath {
    PathKind kind;
    int col;                  /* LP_INDEX: column of the level's table */
    const Expr *key;          /* LP_ROWID / LP_INDEX: the other side of the = */
    bool to_num, to_text;     /* convert the key as the comparison does */
    const Expr *lo, *hi;      /* LP_RANGE: constant rowid bounds (NULL = none) */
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
static int level_col(const SourceList *sl, int k, const Expr *e) {
    if (e->kind != EX_COLUMN || e->depth != 0) return -1;
    const Source *s = &sl->src[k];
    if (e->col < s->base || e->col > s->base + s->t->ncols) return -1;
    return e->col - s->base;
}

/* A key for level k: fixed while the level runs (a constant, an outer
 * query's column, or a column of an earlier level). */
static bool key_ok(const SourceList *sl, int k, const Expr *e) {
    if (e->konst) return true;
    if (e->kind != EX_COLUMN) return false;
    return e->depth > 0 || (e->col >= 0 && e->col < sl->src[k].base);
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
    TableKey k = {xmalloc(sizeof(int)), 1, false, NULL};
    k.cols[0] = col;
    vec_push(&t->indexes, k);
    return true;
}

static bool eq_term(const SourceList *sl, int k, const Expr *w, LevelPath *p) {
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    Table *t = sl->src[k].t;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *key = side ? w->a : w->b;
        int col = level_col(sl, k, c);
        if (col < 0 || !key_ok(sl, k, key)) continue;
        bool rowid = col == t->ncols || col == t->ipk;
        int fa = rowid ? AFF_INTEGER : c->aff, fb = expr_aff(key);
        /* the comparison would convert the column side */
        bool conv = (num_aff(fb) && !num_aff(fa)) || (fa == -1 && fb == AFF_TEXT);
        if (!rowid && t->auto_index) {
            if (!auto_index_add(t, col, fb, conv)) continue;
        } else if (conv || (!rowid && !colidx_covers(t, col))) {
            continue;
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

/* Level 0: rowid BETWEEN c1 AND c2, rowid < c, c < rowid, … */
static bool range_term(const SourceList *sl, const Expr *w, LevelPath *p) {
    const Table *t = sl->src[0].t;
    memset(p, 0, sizeof *p);
    if (w->kind == EX_BETWEEN) {
        int col = level_col(sl, 0, w->a);
        if (w->negated || !(col == t->ncols || col == t->ipk) || !w->b->konst || !w->c->konst) return false;
        p->lo = w->b;
        p->hi = w->c;
    } else if (w->kind == EX_BINARY && w->op >= OP_LT && w->op <= OP_GE) {
        OpKind op = w->op;
        const Expr *c = w->a, *k = w->b;
        if (level_col(sl, 0, c) < 0) { /* c op k with the column on the right: flip */
            c = w->b;
            k = w->a;
            op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : OP_LE;
        }
        int col = level_col(sl, 0, c);
        if (!(col == t->ncols || col == t->ipk) || !k->konst) return false;
        if (op == OP_LT || op == OP_LE) p->hi = k, p->hi_strict = op == OP_LT;
        else p->lo = k, p->lo_strict = op == OP_GT;
    } else {
        return false;
    }
    p->kind = LP_RANGE;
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
    if ((eq_term(sl, k, w, &p) || (k == 0 && range_term(sl, w, &p))) && p.kind > best->kind) *best = p;
}

void access_plan_join(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    LevelPath *paths = arena_alloc(sc->ctx->arena, sizeof(LevelPath) * (size_t)sl->n);
    bool any = false;
    for (int k = 0; k < sl->n; k++) {
        LevelPath *p = &paths[k];
        p->kind = LP_SCAN;
        if (sl->src[k].t->rows.len < 16) continue; /* a scan is as fast */
        if (k > 0) find_terms(sl, k, sc->items[k].on, p);
        if (sc->items[k].join != JOIN_LEFT) find_terms(sl, k, where, p);
        any = any || p->kind != LP_SCAN;
    }
    sc->paths = any ? paths : NULL;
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
    Value key;
    if (!eval_quiet(ctx, p->key, &key)) return; /* ON / WHERE reports it */
    if (p->to_num) key = apply_affinity(ctx->arena, key, AFF_NUMERIC);
    else if (p->to_text) key = apply_affinity(ctx->arena, key, AFF_TEXT);
    if (p->kind == LP_ROWID) {
        if (colidx_rowid_span(t, &key, false, &key, false, &p->from, &p->to)) p->mode = LM_RANGE;
    } else if (colidx_equal(t, p->col, key, &p->list, &p->n)) {
        p->mode = LM_LIST;
    }
}

const Row *access_level_next(Scan *sc, int k) {
    const LevelPath *p = &sc->paths[k];
    const Table *t = sc->sl->src[k].t;
    size_t i = (size_t)++sc->pos[k];
    if (p->mode == LM_LIST) {
        if (i >= p->n) return NULL;
        i = p->list[i];
    } else if (p->mode == LM_RANGE) {
        i += p->from;
        if (i >= p->to) return NULL;
    }
    return i < t->rows.len ? t->rows.items[i] : NULL;
}
