/* What the terms of a join on constants say about its outermost table and
 * about other tables' columns (access_derive, access_plan_outer in
 * exec_int.h). */
#include "colcache.h"
#include "colindex.h"
#include "exec_int.h"

#include <string.h>

enum { TERMS = 32, MORE = 16, BIG_ROWS = 2048 };

typedef struct Terms {
    const Expr *w[TERMS];
    int n;
} Terms;

static void split(const Expr *w, Terms *t) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        split(w->a, t);
        split(w->b, t);
    } else if (t->n < TERMS) {
        t->w[t->n++] = w;
    }
}

static Expr *and_also(Arena *a, Expr *chain, Expr *w) {
    if (!chain) return w;
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = EX_BINARY;
    e->op = OP_AND;
    e->a = chain;
    e->b = w;
    return e;
}

/* ---- terms that follow ----
 * a.x = b.y AND b.y < 5 gives a.x < 5: an index on a.x, or an outer loop
 * over a, can use what the query says about b (SQLite's "transitive
 * constraints"). */

static bool num_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

static bool plain_col(const Expr *e) { return e && e->kind == EX_COLUMN && e->depth == 0; }

/* col = col between two tables, whose values then compare alike with any
 * constant: the same affinity, or both numeric ones, no collation. */
static bool equal_cols(const SourceList *sl, const Expr *w) {
    if (w->kind != EX_BINARY || w->op != OP_EQ || w->coll || !plain_col(w->a) || !plain_col(w->b)) return false;
    if (w->a->aff != w->b->aff && !(num_aff(w->a->aff) && num_aff(w->b->aff))) return false;
    return access_src_of_col(sl, w->a->col) != access_src_of_col(sl, w->b->col);
}

/* The column a term compares with constants (=, <, <=, >, >=, BETWEEN, IN)
 * or, by =, with an enclosing query's column: where it stands in w. */
static Expr *const *const_term(const Expr *w) {
    if (w->coll || w->negated || w->rown) return NULL;
    if (w->kind == EX_BETWEEN) return plain_col(w->a) && w->b->konst && w->c->konst ? &w->a : NULL;
    if (w->kind == EX_IN) {
        if (w->sub || w->nargs < 1 || !plain_col(w->a)) return NULL;
        for (int i = 0; i < w->nargs; i++) {
            if (!w->args[i]->konst) return NULL;
        }
        return &w->a;
    }
    if (w->kind != EX_BINARY || !(w->op == OP_EQ || (w->op >= OP_LT && w->op <= OP_GE))) return NULL;
    for (int side = 0; side < 2; side++) {
        const Expr *k = side ? w->a : w->b;
        if (!plain_col(side ? w->b : w->a)) continue;
        if (k->konst || (w->op == OP_EQ && k->kind == EX_COLUMN && k->depth > 0)) return side ? &w->b : &w->a;
    }
    return NULL;
}

static bool can_look_up(const SourceList *sl, const Expr *col) {
    const int s = access_src_of_col(sl, col->col);
    if (s < 0) return false;
    const Table *t = sl->src[s].t;
    const int c = col->col - sl->src[s].base;
    return c == t->ncols || c == t->ipk || colidx_of(t, c);
}

void access_derive(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    sc->derived = NULL;
    Terms all = {.n = 0}, eq = {.n = 0};
    split(where, &all);
    for (int j = 1; j < sl->n; j++) split(sc->items[j].on, &all);
    int consts = 0;
    for (int i = 0; i < all.n; i++) {
        if (equal_cols(sl, all.w[i])) eq.w[eq.n++] = all.w[i];
        else if (const_term(all.w[i])) consts++;
    }
    if (!eq.n || !consts) return;
    Arena *a = sc->ctx->arena;
    Expr *chain = NULL;
    int more = 0;
    for (int i = 0; i < all.n; i++) {
        Expr *const *at = equal_cols(sl, all.w[i]) ? NULL : const_term(all.w[i]);
        if (!at) continue;
        const Expr *reach[TERMS + 1] = {*at}; /* the columns equal to it */
        int n = 1;
        for (int r = 0; r < n; r++) {
            for (int j = 0; j < eq.n; j++) {
                for (int side = 0; side < 2; side++) {
                    const Expr *from = side ? eq.w[j]->b : eq.w[j]->a, *to = side ? eq.w[j]->a : eq.w[j]->b;
                    bool known = from->col != reach[r]->col;
                    for (int x = 0; x < n && !known; x++) known = reach[x]->col == to->col;
                    if (known || n > TERMS || more == MORE) continue;
                    reach[n++] = to;
                    if (!can_look_up(sl, to)) continue;
                    Expr *w = arena_alloc(a, sizeof *w);
                    *w = *all.w[i];
                    if (at == &all.w[i]->a) w->a = (Expr *)to;
                    else w->b = (Expr *)to;
                    chain = and_also(a, chain, w);
                    more++;
                }
            }
        }
    }
    sc->derived = chain;
}

/* ---- the outermost table ---- */

/* A copy of w, a term on source s alone, as a scan of that table by itself
 * numbers its columns. */
static Expr *rebased(Arena *a, const Expr *w, const Source *s) {
    if (!w) return NULL;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = *w;
    if (e->cache) e->cache = &e->cache_store;
    if (e->kind == EX_COLUMN && e->depth == 0) {
        e->col -= s->base;
        if (e->col == s->t->ncols) e->col = -1;
    }
    e->a = rebased(a, w->a, s);
    e->b = rebased(a, w->b, s);
    e->c = rebased(a, w->c, s);
    if (w->nargs) {
        e->args = arena_alloc(a, sizeof(Expr *) * (size_t)w->nargs);
        for (int i = 0; i < w->nargs; i++) e->args[i] = rebased(a, w->args[i], s);
    }
    return e;
}

void access_plan_outer(Scan *sc, const Expr *where) {
    const SourceList *sl = sc->sl;
    const int k = sc->ord ? sc->ord[0] : 0;
    const Source *s = &sl->src[k];
    const Table *t = s->t;
    sc->outer = NULL;
    if (sc->rj || s->lateral || t->stream || t->gen || t->rows.len < 16 || !access_level_scans(sc, k)) return;
    Terms all = {.n = 0};
    split(where, &all);
    split(sc->derived, &all);
    for (int j = 1; j < sl->n && access_all_inner(sc, where); j++) split(sc->items[j].on, &all);
    Arena *a = sc->ctx->arena;
    Expr *own = NULL;
    const bool big = t->rows.len >= BIG_ROWS && colcache_on();
    for (int i = 0; i < all.n; i++) {
        const Expr *w = all.w[i];
        if (w->konst || !access_local_to(sl, k, w)) continue;
        Expr *const *at = big ? NULL : const_term(w); /* (small: only what an index can find) */
        if (big || (at && can_look_up(sl, *at))) own = and_also(a, own, rebased(a, w, s));
    }
    if (!own) return;
    Source *src = arena_alloc(a, sizeof *src);
    *src = *s;
    src->base = 0;
    SourceList *one = arena_alloc(a, sizeof *one);
    *one = (SourceList){.src = src, .n = 1, .width = t->ncols + 1};
    EvalCtx *ctx = arena_alloc(a, sizeof *ctx); /* (its rows are not the join's) */
    *ctx = *sc->ctx;
    Scan *o = arena_alloc(a, sizeof *o);
    scan_init(o, one, &sc->items[k], ctx);
    scan_narrow(o, own);
    if (o->failed) sc->failed = true;
    else if (o->narrowed || o->cc_n) sc->outer = o;
}
