/* Scalar subqueries that aggregate the rows of one key, for all keys at
 * once (select_int.h). */
#include "cold.h"
#include "colindex.h"
#include "functions.h"
#include "keymap.h"
#include "nearcap.h"
#include "select_int.h"
#include "textset.h"
#include "vecscan.h"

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
    int64_t least;       /* the least key; */
    uint32_t *place;     /* 1 + the place of the result of each number from there on, */
    size_t span;         /* so many (0: the keys lie too far apart, or are no integers) */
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

static bool holds(const Expr *e, const Select *sub) {
    if (!e || e->sub == sub) return e != NULL;
    if (holds(e->a, sub) || holds(e->b, sub) || holds(e->c, sub)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (holds(e->args[i], sub)) return true;
    }
    return false;
}

Expr *where_plain_terms(Arena *a, Expr *w) {
    if (w->kind != EX_BINARY || w->op != OP_AND) return cold_plain(w) ? w : NULL;
    Expr *l = where_plain_terms(a, w->a), *r = where_plain_terms(a, w->b);
    if (!l || !r) return l ? l : r;
    Expr *and = arena_alloc(a, sizeof *and);
    *and = (Expr){.kind = EX_BINARY, .op = OP_AND, .off = w->off, .a = l, .b = r};
    return and;
}

/* About so many rows of the query around ask for it: those that WHERE's other
 * terms let pass; or there is no WHERE, and ORDER BY or the query's groups go
 * by it (0: not known). */
static size_t asked(const EvalCtx *ctx, const Select *sub) {
    const Select *s = ctx->sel;
    const SourceList *sl = ctx->scope;
    if (!s || s->nfrom != 1 || !sl || sl->n != 1 || sl->src[0].t->gen) return 0;
    const Expr *w = s->where;
    if (w && !s->limit && w->kind == EX_BINARY && w->op == OP_AND && holds(w, sub)) {
        const Source *src = &sl->src[0];
        const Expr *own = where_plain_terms(ctx->arena, s->where);
        const double share = !own ? 1 : src->t->stream ? cold_share(ctx, src->t, own) : share_kept(ctx, src, own);
        return (size_t)(share * (double)(src->t->stream ? table_rows(src->t) : src->t->rows.len));
    }
    bool all = w && !s->limit && holds(w, sub);
    if (!w && s->norder) {
        const int ref = s->order_ref && s->ref_order == s->order ? s->order_ref[0] : -1;
        all = holds(ref >= 0 ? s->res[ref] : s->order[0].e, sub);
    }
    bool groups = s->ngroup > 0;
    for (int i = 0; i < s->nres && !groups && !w && !all; i++) groups = has_aggregate(s->res[i]);
    for (int i = 0; i < s->nres && groups && !w && !all; i++) all = holds(s->res[i], sub);
    return all ? table_rows(sl->src[0].t) : 0;
}

/* Does e read no other columns of t than the first two items of k? */
static bool within(const Expr *e, const Table *t, const TableKey *k) {
    if (!e) return true;
    if (e->kind == EX_COLUMN && !e->depth) return e->col < 0 || e->col == t->ipk || e->col == t->ncols || e->col == k->cols[0] || (k->n > 1 && e->col == k->cols[1]);
    if (!within(e->a, t, k) || !within(e->b, t, k) || !within(e->c, t, k)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!within(e->args[i], t, k)) return false;
    }
    return true;
}

/* … and so the whole subquery (its data may be all that is read of a table in the file: cold_cover.h). */
static bool by_index(const Table *t, const Select *sub) {
    for (size_t i = 0; i < t->keys.len + t->indexes.len; i++) {
        const TableKey *k = i < t->keys.len ? &t->keys.items[i] : &t->indexes.items[i - t->keys.len];
        if (within(sub->cols[0].e, t, k) && within(sub->where, t, k)) return true;
    }
    return false;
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
        cold = cold || table_cold(t);
    }
    if (rows < SUB_GROUPS_ROWS) return g;
    enum { RUN_NS = 400, COLD_NS = 3000 };
    const int of_file = sub->nfrom == 1 && by_index(sub_table(ctx, sub, 0), sub) ? 60 : 110;
    const bool capped = sub->nfrom == 1 && !cold && g->k.rest && near_capped((EvalCtx *)ctx, &(Source){.t = sub_table(ctx, sub, 0)}, g->k.rest);
    g->worth = rows < 1024 ? 0 : (int64_t)rows * (cold ? of_file : capped ? 10 : distances(e) || g->k.in->aff >= AFF_NUMERIC ? 20 : 60);
    if ((int64_t)asked(ctx, sub) * (cold ? COLD_NS : RUN_NS) > g->worth * 3 / 2) g->worth = 0;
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
    if (v[0].type == VT_INT) vec_push(&g->at.numbers, v[0].u.i);
    return true;
}

/* The places by the keys themselves, where these lie close together. */
static void by_number(SubGroups *g, Arena *a) {
    const size_t n = g->at.results.len;
    const int64_t *k = g->at.numbers.items;
    int64_t least = INT64_MAX, most = INT64_MIN;
    if (!n || g->at.numbers.len != n) return;
    for (size_t i = 0; i < n; i++) {
        least = k[i] < least ? k[i] : least;
        most = k[i] > most ? k[i] : most;
    }
    if ((uint64_t)most - (uint64_t)least >= n * 16 + 1024) return;
    g->least = least;
    g->span = (size_t)((uint64_t)most - (uint64_t)least) + 1;
    g->place = arena_alloc(a, sizeof *g->place * g->span);
    for (size_t i = 0; i < n; i++) g->place[(uint64_t)k[i] - (uint64_t)least] = (uint32_t)i + 1;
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
    d->any_order = true;
    if (!g->tried) vec_push(&db->sub_groups, &g->at);
    g->tried = true;
    keymap_free(&g->at.keys);
    keymap_init(&g->at.keys);
    g->at.results.len = g->at.numbers.len = 0;
    DbError scratch = {0};
    RowSink sink = {.begin = begin, .row = add_row, .ud = g, .err = &scratch};
    const uint64_t colds = db->cold_uses;
    int64_t again;
    const bool ok = sub_run_all(ctx, d, &sink, sub->xspent, &again);
    if (ok) sub_release(ctx, colds, g->at.results.items, g->at.results.len);
    if (ok) by_number(g, eval_kept(ctx));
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
    size_t at = SIZE_MAX;
    if (v.type == VT_INT && g->span) {
        const uint64_t i = (uint64_t)v.u.i - (uint64_t)g->least;
        if (i < g->span && g->place[i]) at = g->place[i] - 1;
    } else if (v.type != VT_NULL) {
        at = keymap_find(&g->at.keys, &v, 1);
    }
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
        vec_free(&h->numbers);
        textset_free(h->held);
    }
    vec_free(&db->sub_groups);
}
