/* A join's outermost table, when all its rows are read: those whose key no
 * row of an inner table has that passes its own conditions give nothing.
 * SELECT … FROM sales s JOIN prod p ON p.id = s.prod_id WHERE p.cat = 'x'
 * reads the ids of the category first, and then of sales only the rows with
 * one of them, by the copy of the column prod_id, at a few ns a row; a lookup
 * and the row itself take a hundred. The loops and their order stay as they
 * are, so the rows (and sums of REALs) come as they did. SQLite has Bloom
 * filters for this, tested row by row.
 *
 * The filter is a term `key IN (SELECT …)` more for the scan of the table
 * alone (access_plan_outer), with a subquery that has its answer already.
 * Memory: the arena of the scan. */
#include "colcache.h"
#include "exec_int.h"
#include "joincost_int.h"

#include <string.h>

#define KEPT_MOST 0.6 /* of the rows: else it is not worth it */
enum { MIN_ROWS = ROWS_FROM(4096), FEW_LEFT = ROWS_FROM(2000) /* rows of the outermost table that its own conditions leave */, STOPS = 5000, KEYS_MOST = 1 << 20 };

/* Are the values of a and b compared as they are, or both as numbers? */
static bool alike(const Expr *a, const Expr *b) {
    const int x = expr_affinity_of(a), y = expr_affinity_of(b);
    const bool nx = x == AFF_INTEGER || x == AFF_REAL || x == AFF_NUMERIC, ny = y == AFF_INTEGER || y == AFF_REAL || y == AFF_NUMERIC;
    return (nx && ny) || x == y || (x == AFF_TEXT && y < 0) || (y == AFF_TEXT && x < 0);
}

/* Is w `key of s = key of another inner table`? *d: that table. */
static bool key_term(const Scan *sc, int s, const Expr *w, int from, const Expr **key, const Expr **theirs, int *d) {
    if (sc->fills[from] || w->kind != EX_BINARY || w->op != OP_EQ || w->rown || w->coll) return false;
    for (int side = 0; side < 2; side++) {
        *key = side ? w->b : w->a;
        *theirs = side ? w->a : w->b;
        const uint32_t mine = access_reads(sc->sl, *key), other = access_reads(sc->sl, *theirs);
        if (mine != 1u << s || !other || (other & (other - 1)) || other == UINT32_MAX) continue;
        *d = __builtin_ctz(other);
        const Source *src = &sc->sl->src[*d];
        const Table *t = src->t;
        if (sc->fills[*d] || src->lateral || t->stream || t->gen || t->fts || t->origin || t->partial) return false;
        return early_plain(*key) && early_plain(*theirs) && !expr_collation(*key) && !expr_collation(*theirs) && alike(*key, *theirs);
    }
    return false;
}

/* The share of s's rows whose key is one that source d's rows leave. */
static double kept_by(const Scan *sc, int s, const Expr *key, int d) {
    const Table *t = sc->sl->src[s].t, *u = sc->sl->src[d].t;
    if (u->rows.len > KEYS_MOST || u->rows.len > t->rows.len / 4) return 1;
    const double pass = own_passing(sc, u, access_own_terms(sc, d));
    const int c = access_level_col(sc->sl, s, key);
    if (c < 0) return pass;
    const double distinct = (double)t->rows.len / own_per_key(t, c, sc->ctx->arena), kept = (double)u->rows.len * pass / distinct;
    return kept < 1 ? kept : 1;
}

/* The values of e, bound in the join, of source d's rows that pass its own
 * conditions, as a subquery that ran. NULL: an error in one of them (a row
 * that the join would not have asked for, perhaps). */
static Select *keys_of(Scan *sc, int d, const Expr *e) {
    Arena *a = sc->ctx->arena;
    Expr *own = (Expr *)access_own_terms(sc, d);
    const Expr *mine = access_rebased(a, e, &sc->sl->src[d]);
    Scan *x = access_alone(sc, d);
    DbError scratch = {0};
    x->ctx->err = &scratch;
    x->ctx->scope = x->sl;
    x->can_stream = false;
    scan_narrow(x, own);
    if (!x->narrowed) scan_cc_now(x, sc->sl->src[d].t);
    VEC(Value) v = {0};
    bool ok = !x->failed;
    while (ok && scan_next(x, &ok)) {
        Value one;
        bool keep = true;
        ok = (x->exact || scan_where_ok(x, x->ctx, own, &keep)) && (!keep || eval_expr(x->ctx, mine, &one));
        if (ok && keep && one.type != VT_NULL) vec_push(&v, one);
    }
    Select *sub = NULL;
    if (ok && !scratch.set) {
        sub = arena_alloc(a, sizeof *sub);
        sub->ran = sub->cached = true;
        sub->ncache = v.len;
        sub->cache = arena_alloc_raw(a, sizeof(Value) * (v.len + 1));
        if (v.len) memcpy(sub->cache, v.items, sizeof(Value) * v.len);
        const Expr **res = arena_alloc(a, sizeof *res);
        res[0] = sub->res0 = mine;
        sub->res = res;
        sub->nres = 1;
    }
    vec_free(&v);
    return sub;
}

Expr *key_filters(Scan *sc, int s, const Expr *own) {
    const Source *src = &sc->sl->src[s];
    const Table *t = src->t;
    const size_t n = t->rows.len;
    const Db *db = sc->ctx->db;
    if (n < MIN_ROWS || !db || db->dry || (sc->may_stop && sc->ctx->sel && sc->ctx->sel->correlated) || own_passing(sc, t, own) * (double)n < FEW_LEFT) return NULL;
    Expr *all = NULL;
    uint32_t asked = 0; /* tables */
    const Expr *w;
    int from;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        const Expr *key = NULL, *theirs = NULL;
        int d;
        if (!key_term(sc, s, w, from, &key, &theirs, &d) || (asked >> d & 1) || (sc->may_stop && sc->sl->src[d].t->rows.len > STOPS)) continue;
        if (kept_by(sc, s, key, d) > KEPT_MOST) continue;
        asked |= 1u << d;
        Select *sub = keys_of(sc, d, theirs);
        if (!sub) continue;
        Expr *in = arena_alloc(sc->ctx->arena, sizeof *in);
        *in = (Expr){.kind = EX_IN, .a = access_rebased(sc->ctx->arena, key, src), .sub = sub, .off = w->off, .end = w->end};
        plan_note((Db *)db, "FILTER %s BY THE KEYS OF %s", src->name, sc->sl->src[d].name);
        if (!all) {
            all = in;
            continue;
        }
        Expr *both = arena_alloc(sc->ctx->arena, sizeof *both);
        *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = all, .b = in};
        all = both;
    }
    return all;
}
