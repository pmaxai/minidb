/* Scalar subqueries that aggregate the rows of one key, for all keys at
 * once (select_int.h). */
#include "colindex.h"
#include "functions.h"
#include "keymap.h"
#include "select_int.h"

#include <string.h>

#ifndef SUB_GROUPS_ROWS
#define SUB_GROUPS_ROWS 1024
#endif

typedef struct SubGroups {
    enum { NEVER, WAITING, DONE } state;
    SubKey k;
    int64_t worth;       /* so many nanoseconds of runs one by one cost as much */
    bool tried;
    SubHeap at;
    const Value *none;   /* the result for a key without rows, once one was asked for */
} SubGroups;

/* Is e a value of the group alone: aggregates and constants, the same every
 * time, and nothing that the order of the rows shows in? */
static bool of_group(const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN || e->sub || e->win || e->kind == EX_STAR || e->agg_out) return false;
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) {
        const AggKind k = aggregate_kind(e);
        if (k == AGG_GROUP_CONCAT || k == AGG_JSON_ARRAY || k == AGG_JSON_OBJECT || k == AGG_PERCENTILE) return false;
        for (int i = 0; i < e->nargs; i++) {
            if (!sub_local(e->args[i])) return false;
        }
        return true;
    }
    if (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet)) return false;
    if (!of_group(e->a) || !of_group(e->b) || !of_group(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!of_group(e->args[i])) return false;
    }
    return true;
}

/* Does e compute a distance? Those of all rows take far less together than one by one. */
static bool distances(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC && e->fdef && strncmp(e->fdef->name, "vec_distance", 12) == 0) return true;
    if (distances(e->a) || distances(e->b) || distances(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (distances(e->args[i])) return true;
    }
    return false;
}

/* Values of both sides that are equal have the same key: no conversion
 * between numbers and texts, no collation. */
static bool same_kind(const Expr *a, const Expr *b) {
    return (a->aff >= AFF_NUMERIC && b->aff >= AFF_NUMERIC) || (a->aff == AFF_TEXT && b->aff == AFF_TEXT);
}

static SubGroups *plan(const EvalCtx *ctx, const Select *sub) {
    SubGroups *g = arena_alloc(ctx->arena, sizeof *g);
    const Expr *e = sub->ncols == 1 ? sub->cols[0].e : NULL;
    if (!e || sub->outer_aggs || !has_aggregate(e) || !of_group(e) || !sub_key(ctx, sub, &g->k) || g->k.coll || !same_kind(g->k.in, g->k.out)) return g;
    size_t rows = 0;
    bool cold = false;
    for (int i = 0; i < sub->nfrom; i++) {
        const Table *t = sub_table(ctx, sub, i);
        if (!t || (sub->from[i].on && !sub_local(sub->from[i].on))) return g;
        rows += table_cold(t) ? t->root_rows : t->rows.len;
        cold = cold || t->cold;
    }
    if (rows < SUB_GROUPS_ROWS) return g;
    g->worth = rows < 1024 ? 0 : (int64_t)rows * (cold ? 150 : distances(e) ? 25 : 60);
    g->state = WAITING;
    return g;
}

/* Rows (key, result) into the map. */
static bool begin(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static bool add_row(RowSink *k, const Value *v) {
    SubGroups *g = k->ud;
    if (v[0].type == VT_NULL) return true; /* (equal to nothing) */
    bool fresh;
    keymap_add(&g->at.keys, v, 1, &fresh);
    vec_push(&g->at.results, v[1]);
    return true;
}

/* The results of all keys: SELECT in, … GROUP BY in. */
static void run_all(EvalCtx *ctx, const Select *sub, SubGroups *g) {
    Db *db = ctx->db;
    Arena *a = ctx->arena;
    Select *d = sub_without_key(ctx, sub, &g->k);
    Expr *k = (Expr *)g->k.in;
    if (expr_collation(k)) { /* (the groups are those of the comparison, not of the column: 'zz' and 'ZZ' are two) */
        k = arena_alloc(a, sizeof *k);
        *k = (Expr){.kind = EX_COLLATE, .a = (Expr *)g->k.in, .has_coll = true, .coll = 0, .aff = g->k.in->aff, .off = g->k.in->off};
    }
    d->cols = arena_alloc(a, sizeof *d->cols * 2);
    d->cols[0] = (ResultCol){k, NULL, "k"};
    d->cols[1] = sub->cols[0];
    d->ncols = 2;
    d->group = arena_alloc(a, sizeof *d->group);
    d->group[0] = k;
    d->ngroup = 1;
    if (!g->tried) vec_push(&db->sub_groups, &g->at);
    g->tried = true;
    keymap_free(&g->at.keys);
    keymap_init(&g->at.keys);
    g->at.results.len = 0;
    DbError scratch = {0};
    RowSink sink = {.begin = begin, .row = add_row, .ud = g, .err = &scratch};
    const uint64_t colds = db->cold_uses;
    int64_t again;
    const bool ok = sub_run_all(ctx, d, &sink, sub->xspent, &again);
    if (ok) sub_release(ctx, colds, g->at.results.items, g->at.results.len);
    if (again) g->worth = again;
    g->state = ok ? DONE : again ? WAITING : NEVER;
}

bool sub_groups_wait(const Select *sub) { return sub->per_key && sub->per_key->state == WAITING; }

bool sub_groups_find(EvalCtx *ctx, const Expr *e, const Value **vals, size_t *n) {
    Select *sub = e->sub;
    const Db *db = ctx->db;
    if (!sub->correlated || !db->memo || db->dry || db->plan) return false;
    SubGroups *g = sub->per_key;
    if (!g) g = sub->per_key = plan(ctx, sub);
    if (g->state == NEVER) return false;
    if (g->state == WAITING) {
        if (sub->xspent < g->worth) return false;
        run_all(ctx, sub, g);
        if (g->state != DONE) return false;
    }
    Expr o = *g->k.out;
    o.depth = 0;
    Value v;
    if (!eval_quiet(ctx, &o, &v)) return false;
    const size_t at = v.type == VT_NULL ? SIZE_MAX : keymap_find(&g->at.keys, &v, 1);
    if (at == SIZE_MAX && !g->none) return false; /* (it runs, and tells: sub_groups_none) */
    *vals = at == SIZE_MAX ? g->none : &g->at.results.items[at];
    *n = 1;
    return true;
}

void sub_groups_none(const Select *sub, const Value *v, size_t n) {
    SubGroups *g = sub->per_key;
    if (g && g->state == DONE && !g->none && n == 1) g->none = v;
}

void sub_groups_free(Db *db) {
    for (size_t i = 0; i < db->sub_groups.len; i++) {
        SubHeap *h = db->sub_groups.items[i];
        keymap_free(&h->keys);
        vec_free(&h->results);
    }
    vec_free(&db->sub_groups);
}
