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
        char *s = arena_alloc(a, 9); /* (a text that its key has all of) */
        uint32_t n = 0;
        for (uint64_t p = (uint64_t)k->v.iv[at]; n < 8 && p; p <<= 8) s[n++] = (char)(p >> 56);
        return v_text(s, n);
    }
    }
}

bool group_scan_copies(Scan *sc, const Select *s, Expr *const *calls, const AggKind *kinds, int nagg, int bare_agg,
                       Arena *a, GroupOut *out, bool *ok) {
    *ok = true;
    *out = (GroupOut){0};
    const int nk = s->ngroup;
    if (nk < 1 || nk > AGG_KEYS_MAX) return false;
    int cols[AGG_COPIES_MAX], kcols[AGG_KEYS_MAX];
    ColView view[AGG_COPIES_MAX], kvs[AGG_KEYS_MAX];
    GroupKey key[AGG_KEYS_MAX];
    size_t lo = 0, hi = 0;
    Table *t = sc->sl->src[0].t;
    for (int k = 0; k < nk; k++) {
        if (!key_form(s->group[k], t, &kcols[k], &key[k].op, &key[k].c)) kcols[k] = -1, key[k].op = 0, key[k].c = 1; /* (computed: agg_copy_setup) */
    }
    const uint32_t *ix = NULL;
    if (!agg_copy_setup(sc, s, calls, kinds, nagg, cols, view, kcols, nk, kvs, &ix, &lo, &hi, NULL, NULL)) return false;
    /* (scan_next ends at a row that is not there, too) */
    const size_t rows = t->rows.len;
    if (!ix && hi > rows) hi = rows;
    for (size_t x = lo; ix && x < hi; x++) {
        if (ix[x] >= rows) hi = x;
    }
    const size_t m = hi - lo;
    for (int k = 0; k < nk; k++) {
        key[k].v = kvs[k];
        key[k].col = kcols[k];
        key[k].short_texts = kcols[k] >= 0 && colcache_short_texts(t, kcols[k]);
    }
    GroupNumbers g;
    if (!group_numbers(t, key, nk, ix, lo, m, &g)) return false;
    out->n = g.n;
    out->row = xmalloc(sizeof *out->row * (g.n + 1));
    out->keys = arena_alloc_raw(a, sizeof(Value) * (g.n * (size_t)nk + 1));
    out->states = arena_alloc(a, sizeof(AggState) * (g.n * (size_t)nagg + 1));
    for (size_t j = 0; j < g.n; j++) {
        const size_t at = ix ? ix[lo + g.first[j]] : lo + g.first[j];
        out->row[j] = at;
        for (int k = 0; k < nk; k++) out->keys[j * (size_t)nk + (size_t)k] = key_value(&key[k], t, at, a);
    }
    const Pass p = {.t = t, .ix = ix, .lo = lo, .m = m, .of = g.of, .states = out->states, .nagg = nagg, .row = out->row, .ctx = sc->ctx};
    for (int i = 0; i < nagg && *ok; i++) {
        if (cols[i] < 0) {
            for (size_t x = 0; x < m; x++) out->states[(size_t)g.of[x] * (size_t)nagg + (size_t)i].count++;
            continue;
        }
        TextBest *tb = kinds[i] == AGG_MIN || kinds[i] == AGG_MAX ? xcalloc(g.n + 1, sizeof(TextBest)) : NULL;
        *ok = agg_pass_any(&p, kinds[i], i, i == bare_agg, calls[i], &view[i], cols[i], tb);
        free(tb);
    }
    group_numbers_free(&g);
    sc->done = true;
    return true;
}
