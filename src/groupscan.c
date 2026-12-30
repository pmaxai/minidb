/* The rows of a scan into groups (select_int.h GroupScan). */
#include "cold.h"
#include "functions.h"
#include "keymap.h"
#include "select_int.h"

#include <string.h>

/* Are they the same, type and all? */
static bool same_values(const Value *a, const Value *b, int n) {
    for (int i = 0; i < n; i++) {
        if (a[i].type != b[i].type) return false;
        if (a[i].type == VT_INT || a[i].type == VT_REAL ? a[i].u.i != b[i].u.i : a[i].type != VT_NULL && (a[i].n != b[i].n || a[i].type == VT_VECTOR || (a[i].u.s != b[i].u.s && memcmp(a[i].u.s, b[i].u.s, a[i].n) != 0))) return false;
    }
    return true;
}

/* The group with the values key (one more, *fresh, if there is none). */
static size_t group_of(GroupScan *g, KeyMap *m, const Value *key, Value *folded, bool *fresh) {
    const int n = g->s->ngroup;
    if (!n) {
        *fresh = !g->groups.len;
        return 0;
    }
    if (g->runs) { /* (equal to the row before, or to none) */
        if (g->groups.len) {
            const Value *last = g->groups.items[g->groups.len - 1].key;
            int i = 0;
            while (i < n && value_compare(last[i], key[i]) == 0) i++;
            if (i == n) return *fresh = false, g->groups.len - 1;
        }
        *fresh = true;
        return g->groups.len;
    }
    if (g->coll) { /* equal under the terms' collations: one group */
        for (int i = 0; i < n; i++) folded[i] = value_coll_key(g->sc->ctx->arena, key[i], g->coll[i]);
        key = folded;
    }
    const size_t was = g->last;
    if (was < g->groups.len && !g->coll && same_values(g->groups.items[was].key, key, n)) return *fresh = false, was; /* (rows of one group often lie together) */
    return g->last = keymap_add(m, key, n, fresh);
}

enum { READS = 4 };

/* The columns that the GROUP BY terms are worked out from, at[0..n): rows with the same values there
 * are of one group. How many there are now (n: so far); -1: too many, or other things are read. */
static int columns_of(const Expr *e, int *at, int n) {
    if (!e || n < 0 || e->konst) return n;
    if (e->sub || e->win || e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX || (e->kind == EX_FUNC && (!e->fdef || e->fdef->nondet))) return -1;
    if (e->kind == EX_COLUMN) {
        if (e->col < 0 || e->depth) return -1;
        for (int i = 0; i < n; i++) {
            if (at[i] == e->col) return n;
        }
        if (n == READS) return -1;
        at[n++] = e->col;
        return n;
    }
    n = columns_of(e->c, at, columns_of(e->b, at, columns_of(e->a, at, n)));
    for (int i = 0; i < e->nargs; i++) n = columns_of(e->args[i], at, n);
    return n;
}

/* Everything from column copies, if that can be. */
static bool from_copies(GroupScan *g, bool *ok) {
    const Table *t = g->sc->sl->n ? g->sc->sl->src[0].t : NULL;
    if (g->bare_agg >= 0 && g->calls[g->bare_agg]->args[0]->agg_filter) return false; /* (a NULL there does not say whether FILTER left the row out) */
    Arena *a = g->sc->ctx->arena;
    AggState *states = arena_alloc(a, sizeof(AggState) * (size_t)(g->nagg + 1));
    size_t rowpos;
    bool any;
    if (agg_scan_copies(g->sc, g->s, g->calls, g->kinds, g->nagg, g->bare_agg, states, &rowpos, &any, ok)) {
        if (!*ok || !any) return true;
        const Row *r = t->rows.items[rowpos];
        vec_push(&g->groups, ((Group){.row = r->vals, .rowid = r->rowid, .states = states, .key = arena_alloc_raw(a, sizeof(Value))}));
        return true;
    }
    GroupOut go;
    if (g->s->ngroup < 1 || !*ok || g->sc->done || g->coll || !group_scan_copies(g->sc, g->s, g->calls, g->kinds, g->nagg, g->bare_agg, a, &go, ok)) return false;
    vec_reserve(&g->groups, go.n + 1);
    for (size_t i = 0; i < go.n; i++) {
        const Row *r = t->rows.items[go.row[i]];
        vec_push(&g->groups, ((Group){.row = r->vals, .rowid = r->rowid, .states = go.states + i * (size_t)g->nagg, .key = go.keys + i * (size_t)g->s->ngroup}));
    }
    free(go.row);
    return true;
}

/* The current row into group gr. */
static bool step(GroupScan *g, Group *gr) {
    EvalCtx *ctx = g->sc->ctx;
    const size_t alike = g->counts || g->sc->counted ? g->sc->alike : 1;
    for (int i = 0; i < g->nagg; i++) {
        AggState *st = &gr->states[i];
        const int64_t before = st->count;
        if (!agg_step(st, g->kinds[i], g->calls[i], ctx)) return false;
        if (alike > 1 && (g->kinds[i] == AGG_COUNT_STAR || (g->kinds[i] == AGG_COUNT && !g->calls[i]->distinct))) {
            st->count += (st->count - before) * (int64_t)(alike - 1);
        }
    }
    return true;
}

/* No groups, nothing but count(*), and no row left to test: one row tells
 * the bare columns' values, the others are only counted. */
static bool only_counts(const GroupScan *g) {
    if (g->s->ngroup || g->sc->counted || g->bare_agg >= 0 || g->one_end || (g->s->where && !g->sc->exact)) return false;
    for (int i = 0; i < g->nagg; i++) {
        if (g->kinds[i] != AGG_COUNT_STAR) return false;
    }
    return g->nagg > 0;
}

bool group_rows(GroupScan *g) {
    Scan *sc = g->sc;
    const Select *s = g->s;
    EvalCtx *ctx = sc->ctx;
    Arena *a = ctx->arena;
    const Table *one = sc->sl->n == 1 ? sc->sl->src[0].t : NULL;
    /* (the values of the current row, where its place is used again for the next one) */
    const bool passing = sc->sl->n > 1 || (one && one->stream);
    const size_t width = (size_t)g->read;
    bool ok = true;
    if (g->pre && join_groups_parents(g->pre)) return join_groups_by_parent(g->pre, g);
    if (g->copies && from_copies(g, &ok)) return ok;
    const bool counted = only_counts(g);
    KeyMap m;
    keymap_init(&m);
    Value *key = arena_alloc(a, sizeof(Value) * (size_t)(s->ngroup + 1)), *folded = arena_alloc(a, sizeof(Value) * (size_t)(s->ngroup + 1));
    int reads[READS], nreads = 0;
    bool plain = true; /* (nothing to work out) */
    for (int i = 0; i < s->ngroup; i++) {
        nreads = columns_of(s->group[i], reads, nreads);
        plain = plain && s->group[i]->kind == EX_COLUMN;
    }
    if (plain || !one || !one->stream) nreads = 0;
    Value before[READS] = {{0}}; /* … in the row before, of group g->last */
    bool same = false;
    while (ok && (g->near ? nearest_next(g->near, &ok) : scan_next(sc, &ok))) {
        bool keep = true;
        if (sc->counted) sc->alike = cold_stream_alike(one, ctx->rowid);
        if (!sc->exact && !g->near) ok = scan_where_ok(sc, ctx, s->where, &keep);
        if (!ok || !keep) continue;
        same = nreads > 0 && g->groups.len > 0;
        for (int i = 0; i < nreads; i++) {
            const Value v = ctx->row[reads[i]];
            same = same && v.type <= VT_REAL && same_values(&v, &before[i], 1); /* (a text's bytes may be gone by now) */
            before[i] = v;
        }
        for (int i = 0; i < s->ngroup && ok && !same; i++) ok = eval_expr(ctx, s->group[i], &key[i]);
        if (!ok) break;
        bool fresh = false;
        const size_t at = same ? g->last : group_of(g, &m, key, folded, &fresh);
        if (fresh) {
            if (g->first && (int64_t)at >= g->first) break; /* (the groups before it are complete) */
            Group ng = {.states = arena_alloc(a, sizeof(AggState) * (size_t)g->nagg), .key = arena_alloc_raw(a, sizeof(Value) * (size_t)s->ngroup)};
            if (passing) ng.buf = arena_alloc_raw(a, sizeof(Value) * width);
            memcpy(ng.key, key, sizeof(Value) * (size_t)s->ngroup);
            vec_push(&g->groups, ng);
        }
        Group *gr = &g->groups.items[at];
        if (!g->pre || !join_groups_add(g->pre, ctx, gr->states, &g->lost)) ok = step(g, gr);
        if (g->lost) break;
        /* Bare columns as in SQLite: the group's first row, or with min()/
         * max() the row where the last of them last took a new value (by an
         * index without one: the first row). */
        if (fresh || (g->bare_agg >= 0 && gr->states[g->bare_agg].hit && !(g->one_end && !gr->states[g->bare_agg].count))) {
            if (passing) memcpy(gr->buf, ctx->row, sizeof(Value) * width);
            gr->row = passing ? gr->buf : ctx->row;
            gr->rowid = ctx->rowid;
        }
        if (ok && fresh && counted) {
            const int64_t rest = scan_skip(sc, INT64_MAX);
            for (int i = 0; i < g->nagg; i++) gr->states[i].count += rest;
        }
        if (ok && g->one_end) { /* (NULLs come first: before the smallest value, after the largest) */
            Value v = v_null();
            if (!sc->reverse) ok = eval_expr(ctx, g->calls[0]->args[0], &v);
            if (sc->reverse || v.type != VT_NULL) break;
        }
    }
    keymap_free(&m);
    return ok;
}

void groups_free(GroupScan *g) {
    for (size_t i = 0; i < g->groups.len; i++) {
        for (int k = 0; k < g->nagg && !g->borrowed; k++) {
            if (g->calls[k]->distinct) agg_free(&g->groups.items[i].states[k]); /* (others hold nothing) */
        }
    }
    vec_free(&g->groups);
}
