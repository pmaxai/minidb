/* The rows of a scan into groups (select_int.h GroupScan). */
#include "select_int.h"
#include "strbuf.h"

#include <string.h>

/* Which group has a key. One term with integer values (or integral reals,
 * as distinct_key folds them): an open-addressing map of the numbers; else
 * by the bytes of distinct_key. */
typedef struct GroupMap {
    size_t cap, used; /* of the numbers, load <= 1/2 */
    int64_t *num;
    uint32_t *at; /* group + 1, 0: free */
    HashMap bytes;
    StrBuf key;
} GroupMap;

static size_t place(const GroupMap *m, int64_t v) {
    size_t i = (size_t)(((uint64_t)v * 0x9E3779B97F4A7C15ull) >> 32) & (m->cap - 1);
    while (m->at[i] && m->num[i] != v) i = (i + 1) & (m->cap - 1);
    return i;
}

static void grow(GroupMap *m) {
    GroupMap n = *m;
    n.cap = m->cap ? m->cap * 2 : 64;
    n.num = xmalloc(sizeof *n.num * n.cap);
    n.at = xcalloc(n.cap, sizeof *n.at);
    for (size_t i = 0; i < m->cap; i++) {
        if (!m->at[i]) continue;
        const size_t j = place(&n, m->num[i]);
        n.num[j] = m->num[i];
        n.at[j] = m->at[i];
    }
    free(m->num);
    free(m->at);
    *m = n;
}

static void map_free(GroupMap *m) {
    sb_free(&m->key);
    hm_free(&m->bytes);
    free(m->num);
    free(m->at);
}

static bool integral(Value v, int64_t *i) {
    if (v.type == VT_INT) {
        *i = v.u.i;
        return true;
    }
    if (v.type != VT_REAL || !(v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0)) return false;
    *i = (int64_t)v.u.r;
    return (double)*i == v.u.r;
}

/* The group with the values key (one more, *fresh, if there is none). */
static size_t group_of(GroupScan *g, GroupMap *m, const Value *key, Value *folded, bool *fresh) {
    const int n = g->s->ngroup;
    const size_t next = g->groups.len;
    *fresh = false;
    if (!n) {
        *fresh = !next;
        return 0;
    }
    int64_t v;
    if (n == 1 && !g->coll && integral(key[0], &v)) {
        if (m->used * 2 >= m->cap) grow(m);
        const size_t i = place(m, v);
        if (m->at[i]) return m->at[i] - 1;
        m->num[i] = v;
        m->at[i] = (uint32_t)(next + 1);
        m->used++;
        *fresh = true;
        return next;
    }
    if (g->coll) { /* equal under the terms' collations: one group */
        for (int i = 0; i < n; i++) folded[i] = value_coll_key(g->sc->ctx->arena, key[i], g->coll[i]);
        key = folded;
    }
    distinct_key(&m->key, key, n);
    void *slot = NULL;
    if (hm_get(&m->bytes, m->key.buf, m->key.len, &slot)) return (size_t)(uintptr_t)slot - 1;
    hm_put(&m->bytes, m->key.buf, m->key.len, (void *)(uintptr_t)(next + 1));
    *fresh = true;
    return next;
}

/* Everything from column copies, if that can be. */
static bool from_copies(GroupScan *g, bool *ok) {
    const Table *t = g->sc->sl->n ? g->sc->sl->src[0].t : NULL;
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
    GroupOut *go;
    size_t n;
    if (g->s->ngroup < 1 || !*ok || g->sc->done || g->coll || !group_scan_copies(g->sc, g->s, g->calls, g->kinds, g->nagg, g->bare_agg, a, &go, &n, ok)) return false;
    for (size_t i = 0; i < n; i++) {
        const Row *r = t->rows.items[go[i].rowpos];
        Value *key = arena_alloc_raw(a, sizeof(Value) * 2);
        key[0] = go[i].key;
        key[1] = go[i].key2;
        vec_push(&g->groups, ((Group){.row = r->vals, .rowid = r->rowid, .states = go[i].states, .key = key}));
    }
    free(go);
    return true;
}

/* The current row into group gr. */
static bool step(GroupScan *g, Group *gr) {
    EvalCtx *ctx = g->sc->ctx;
    const size_t alike = g->counts ? g->sc->alike : 1;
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

bool group_rows(GroupScan *g) {
    Scan *sc = g->sc;
    const Select *s = g->s;
    EvalCtx *ctx = sc->ctx;
    Arena *a = ctx->arena;
    const Table *one = sc->sl->n == 1 ? sc->sl->src[0].t : NULL;
    /* (the values of the current row, where its place is used again for the next one) */
    const size_t width = sc->sl->n > 1 ? (size_t)sc->sl->width : one && one->stream ? (size_t)one->ncols : 0;
    bool ok = true;
    if (g->copies && from_copies(g, &ok)) return ok;
    GroupMap m = {0};
    hm_init(&m.bytes, false);
    sb_init(&m.key);
    Value *key = arena_alloc(a, sizeof(Value) * (size_t)(s->ngroup + 1)), *folded = arena_alloc(a, sizeof(Value) * (size_t)(s->ngroup + 1));
    while (ok && scan_next(sc, &ok)) {
        bool keep = true;
        if (!sc->exact) ok = where_ok(ctx, s->where, &keep);
        if (!ok || !keep) continue;
        for (int i = 0; i < s->ngroup && ok; i++) ok = eval_expr(ctx, s->group[i], &key[i]);
        if (!ok) break;
        bool fresh;
        const size_t at = group_of(g, &m, key, folded, &fresh);
        if (fresh) {
            if (g->first && (int64_t)at >= g->first) break; /* (the groups before it are complete) */
            Group ng = {.states = arena_alloc(a, sizeof(AggState) * (size_t)(g->nagg + 1)), .key = arena_alloc_raw(a, sizeof(Value) * (size_t)(s->ngroup + 1))};
            if (width) ng.buf = arena_alloc_raw(a, sizeof(Value) * (width + 1));
            memcpy(ng.key, key, sizeof(Value) * (size_t)s->ngroup);
            vec_push(&g->groups, ng);
        }
        Group *gr = &g->groups.items[at];
        if (!g->pre || !join_groups_add(g->pre, ctx, gr->states, &g->lost)) ok = step(g, gr);
        if (g->lost) break;
        /* Bare columns as in SQLite: the group's first row, or with min()/
         * max() the row where the last of them last took a new value. */
        if (fresh || (g->bare_agg >= 0 && gr->states[g->bare_agg].hit)) {
            if (width) memcpy(gr->buf, ctx->row, sizeof(Value) * width);
            gr->row = width ? gr->buf : ctx->row;
            gr->rowid = ctx->rowid;
        }
        if (ok && g->one_end) { /* (NULLs come first: before the smallest value, after the largest) */
            Value v = v_null();
            if (!sc->reverse) ok = eval_expr(ctx, g->calls[0]->args[0], &v);
            if (sc->reverse || v.type != VT_NULL) break;
        }
    }
    map_free(&m);
    return ok;
}

void groups_free(GroupScan *g) {
    for (size_t i = 0; i < g->groups.len; i++) {
        for (int k = 0; k < g->nagg; k++) {
            if (g->calls[k]->distinct) agg_free(&g->groups.items[i].states[k]); /* (others hold nothing) */
        }
    }
    vec_free(&g->groups);
}
