/* GROUP BY from column copies (exec_int.h group_scan_copies): the rows get
 * the numbers of their groups (groupkeys.h), then each aggregate goes over
 * all rows in a small loop of its own. */
#include <stdlib.h>

#include "aggstep.h"
#include "computed.h"
#include "groupkeys.h"

/* GROUP BY's key from the copy of column col: the value (op 0), or
 * value % c / value / c (op OP_MOD / OP_DIV) with an integer c > 0 (no
 * overflow: the same integers eval_expr gives). */
static bool key_form(const Expr *e, const Table *t, int *col, int *op, int64_t *c) {
    const Expr *x = e;
    *op = 0;
    *c = 1;
    if (e->kind == EX_BINARY && (e->op == OP_MOD || e->op == OP_DIV)) {
        const Expr *b = e->b;
        if (b->kind != EX_LITERAL || b->lit.type != VT_INT || b->lit.u.i <= 0) return false;
        *op = e->op;
        *c = b->lit.u.i;
        x = e->a;
    }
    if (x->kind != EX_COLUMN || x->depth != 0 || x->col < 0 || x->col >= t->ncols) return false;
    *col = x->col;
    return true;
}

/* What the loops below go over: m rows, those from lo on or in ix from
 * there, their groups (of), and the states of the groups, nagg for each. */
typedef struct Pass {
    const Table *t;
    const uint32_t *ix;
    size_t lo, m;
    const uint32_t *of;
    AggState *states;
    int nagg;
    size_t *row; /* per group the row that bare columns are read from */
    EvalCtx *ctx;
} Pass;

/* Aggregate i (kind, argument column col with copy w); track: the rows
 * where it takes a new value are the ones for bare columns; tb: per group
 * (min/max of text). False on an error. */
static inline __attribute__((always_inline)) bool agg_pass(const Pass *p, AggKind kind, int i, bool track, bool listed, Expr *call,
                                                           const ColView *w, int col, TextBest *tb) {
    enum { AHEAD = 16 };
    for (size_t x = 0; x < p->m; x++) {
        const size_t at = listed ? p->ix[p->lo + x] : p->lo + x;
        if (x + AHEAD < p->m) {
            if (listed) {
                __builtin_prefetch(&w->kind[p->ix[p->lo + x + AHEAD]]);
                __builtin_prefetch(&w->iv[p->ix[p->lo + x + AHEAD]]);
            }
            __builtin_prefetch(&p->states[(size_t)p->of[x + AHEAD] * (size_t)p->nagg + (size_t)i], 1);
        }
        const uint32_t g = p->of[x];
        AggState *st = &p->states[(size_t)g * (size_t)p->nagg + (size_t)i];
        if (!step_one(st, kind, call, w, p->t, col, at, p->ctx, tb ? &tb[g] : NULL)) return false;
        if (track && st->hit) p->row[g] = at;
    }
    return true;
}

/* agg_pass with the kind and whether rows are listed as constants: one
 * specialised loop each. */
static bool agg_pass_any(const Pass *p, AggKind kind, int i, bool track, Expr *call, const ColView *w, int col, TextBest *tb) {
#define PASS(K) (p->ix ? agg_pass(p, K, i, track, true, call, w, col, tb) : agg_pass(p, K, i, track, false, call, w, col, tb))
    switch (kind) {
    case AGG_COUNT: return PASS(AGG_COUNT);
    case AGG_SUM: return PASS(AGG_SUM);
    case AGG_TOTAL: return PASS(AGG_TOTAL);
    case AGG_AVG: return PASS(AGG_AVG);
    case AGG_MIN: return PASS(AGG_MIN);
    default: return PASS(AGG_MAX);
    }
#undef PASS
}

/* The value of key k in row at. */
static Value key_value(const GroupKey *k, const Table *t, size_t at, Arena *a) {
    switch (k->v.kind[at]) {
    case 0: return v_null();
    case 1: return v_int(group_key_int(k, k->v.iv[at]));
    case 2: {
        double d;
        memcpy(&d, &k->v.iv[at], sizeof d);
        return v_real(d);
    }
    default: {
        if (k->col < COMPUTED) return t->rows.items[at]->vals[k->col];
        char *s = arena_alloc(a, 17); /* (a text that its key has all of) */
        const uint64_t half[2] = {(uint64_t)k->v.iv[at], k->i2 ? (uint64_t)k->i2[at] : 0};
        for (int i = 0; i < 16; i++) s[i] = (char)(half[i / 8] >> (56 - i % 8 * 8));
        uint32_t n = 16;
        while (n && !s[n - 1]) n--;
        return v_text(s, n);
    }
    }
}

/* The rows of a scan numbered by the values of some expressions. */
typedef struct Keyed {
    Table *t;
    const uint32_t *ix; /* the rows are ix[lo …] (NULL: lo …), m of them */
    size_t lo, m;
    GroupKey key[AGG_KEYS_MAX];
    GroupNumbers g;
} Keyed;

static inline size_t row_of(const Keyed *k, size_t x) { return k->ix ? k->ix[k->lo + x] : k->lo + x; }

/* … and the aggregates' arguments made ready. False: it cannot be done this
 * way, nothing was read. */
static bool keyed_rows(Scan *sc, const Expr *where, Expr *const *keys, int nk, Expr *const *calls, const AggKind *kinds, int nagg, int *cols, ColView *view, Keyed *o) {
    if (nk < 1 || nk > AGG_KEYS_MAX || sc->sl->n != 1) return false;
    int kcols[AGG_KEYS_MAX], op[AGG_KEYS_MAX];
    int64_t by[AGG_KEYS_MAX];
    ColView kvs[AGG_KEYS_MAX];
    size_t hi = 0;
    Table *t = sc->sl->src[0].t;
    for (int k = 0; k < nk; k++) {
        if (!key_form(keys[k], t, &kcols[k], &op[k], &by[k])) kcols[k] = -1, op[k] = 0, by[k] = 1; /* (computed: agg_copy_setup) */
    }
    *o = (Keyed){.t = t};
    if (!agg_copy_setup(sc, where, calls, kinds, nagg, cols, view, keys, kcols, nk, kvs, &o->ix, &o->lo, &hi, NULL, NULL)) return false;
    /* (scan_next ends at a row that is not there, too) */
    const size_t rows = t->rows.len;
    if (!o->ix && hi > rows) hi = rows;
    for (size_t x = o->lo; o->ix && x < hi; x++) {
        if (o->ix[x] >= rows) hi = x;
    }
    o->m = hi - o->lo;
    for (int k = 0; k < nk; k++) {
        o->key[k] = group_key_of(t, &kvs[k], kcols[k]);
        o->key[k].op = op[k];
        o->key[k].c = by[k];
    }
    return group_numbers(t, o->key, nk, o->ix, o->lo, o->m, &o->g);
}

/* Per group the number of different values of column col (copy w), malloc'd;
 * NULL: they are not told apart that way. */
static int64_t *different(const Keyed *k, const ColView *w, int col) {
    const GroupKey of = group_key_of(k->t, w, col);
    GroupNumbers d, g = k->g;
    if (!group_numbers(k->t, &of, 1, k->ix, k->lo, k->m, &d)) return NULL;
    g.of = xmalloc(sizeof *g.of * (k->m + 1));
    g.first = xmalloc(sizeof *g.first * (g.n + 1));
    memcpy(g.of, k->g.of, sizeof *g.of * k->m);
    memcpy(g.first, k->g.first, sizeof *g.first * g.n);
    group_numbers_divide(&d, &g, k->m);
    int64_t *n = xcalloc(k->g.n + 1, sizeof *n);
    for (size_t j = 0; j < d.n; j++) n[k->g.of[d.first[j]]] += w->kind[row_of(k, d.first[j])] != 0;
    group_numbers_free(&d);
    return n;
}

bool group_scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                       Arena *a, GroupOut *out, bool *ok) {
    *ok = true;
    *out = (GroupOut){0};
    const int nk = s->ngroup;
    int cols[AGG_COPIES_MAX];
    ColView view[AGG_COPIES_MAX];
    int64_t *distinct[AGG_COPIES_MAX] = {NULL};
    Keyed r;
    if (!keyed_rows(sc, s->where, s->group, nk, calls, kinds, nagg, cols, view, &r)) return false;
    bool can = true;
    for (int i = 0; i < nagg && can; i++) {
        if (counts_distinct(calls[i], kinds[i])) can = (distinct[i] = different(&r, &view[i], cols[i])) != NULL;
    }
    if (!can) {
        for (int i = 0; i < nagg; i++) free(distinct[i]);
        group_numbers_free(&r.g);
        return false;
    }
    const size_t n = r.g.n;
    out->n = n;
    out->row = xmalloc(sizeof *out->row * (n + 1));
    out->keys = arena_alloc_raw(a, sizeof(Value) * (n * (size_t)nk + 1));
    out->states = arena_alloc(a, sizeof(AggState) * (n * (size_t)nagg + 1));
    for (size_t j = 0; j < n; j++) {
        const size_t at = row_of(&r, r.g.first[j]);
        out->row[j] = at;
        for (int k = 0; k < nk; k++) out->keys[j * (size_t)nk + (size_t)k] = key_value(&r.key[k], r.t, at, a);
    }
    const Pass p = {.t = r.t, .ix = r.ix, .lo = r.lo, .m = r.m, .of = r.g.of, .states = out->states, .nagg = nagg, .row = out->row, .ctx = sc->ctx};
    for (int i = 0; i < nagg && *ok; i++) {
        if (distinct[i]) {
            for (size_t j = 0; j < n; j++) out->states[j * (size_t)nagg + (size_t)i].count = distinct[i][j];
            continue;
        }
        if (cols[i] < 0) {
            for (size_t x = 0; x < r.m; x++) out->states[(size_t)r.g.of[x] * (size_t)nagg + (size_t)i].count++;
            continue;
        }
        TextBest *tb = kinds[i] == AGG_MIN || kinds[i] == AGG_MAX ? xcalloc(n + 1, sizeof(TextBest)) : NULL;
        *ok = agg_pass_any(&p, kinds[i], i, i == bare_agg, calls[i], &view[i], cols[i], tb);
        free(tb);
    }
    for (int i = 0; i < nagg; i++) free(distinct[i]);
    group_numbers_free(&r.g);
    sc->done = true;
    return true;
}

bool scan_different(Scan *sc, const Select *s, const ResultCol *rcs, int ncols) {
    Expr *keys[AGG_KEYS_MAX];
    int nk = 0;
    if (sc->sl->n != 1 || sc->failed || sc->covering || sc->sl->src[0].t->rows.len < AGG_COPIES_MIN_ROWS * 8) return false;
    for (int i = 0; i < ncols; i++) {
        if (rcs[i].e->konst) continue;
        if (nk == AGG_KEYS_MAX || expr_collation(rcs[i].e)) return false;
        keys[nk++] = rcs[i].e;
    }
    Keyed r;
    if (!nk || !keyed_rows(sc, s->where, keys, nk, NULL, NULL, 0, NULL, NULL, &r)) return false;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof *pos * (r.g.n + 1));
    for (size_t j = 0; j < r.g.n; j++) pos[j] = (uint32_t)row_of(&r, r.g.first[j]);
    sc->ix = pos;
    sc->ix_n = r.g.n;
    sc->next = 0;
    sc->ix_key = NULL;
    sc->narrowed = sc->exact = true;
    sc->cc_n = sc->cc_nlike = sc->cc_nexpr = 0;
    sc->cc_where = NULL;
    group_numbers_free(&r.g);
    return true;
}
