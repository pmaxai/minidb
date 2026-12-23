#include "joinkeys.h"

#include <string.h>

typedef enum { ON_EQUAL, ON_LOW, ON_HIGH } KeyUse;

/* The other side of a condition on a column of the level's table. */
typedef struct {
    KeyUse use;
    int col;
    const Expr *e, *term;
    bool strict, to_num, to_text; /* converted as the comparison does */
} Key;

enum { KEYS = 24, WIDE = 16 };

struct KeyedLevel {
    const TableKey *k;
    int n;                /* its first columns are equal to eq[0..n) */
    Key eq[WIDE], lo, hi; /* and the next lies between lo and hi (e NULL: no bound) */
};

typedef struct {
    Key at[KEYS];
    int n;
} Keys;

static bool num_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

static void add_key(const Scan *sc, int k, const Expr *w, const Expr *own, const Expr *other, KeyUse use, bool strict, Keys *ks) {
    const Table *t = sc->sl->src[k].t;
    const int col = access_level_col(sc->sl, k, own);
    if (ks->n == KEYS || col < 0 || col == t->ncols || col == t->ipk || w->coll) return; /* (BINARY order) */
    if (!access_key_ok(sc->sl, sc->lvl, k, other) || access_conv_col(own->aff, other)) return;
    const int fb = access_expr_aff(other);
    ks->at[ks->n++] = (Key){.use = use, .col = col, .e = other, .term = w, .strict = strict,
                            .to_num = num_aff(own->aff) && !num_aff(fb), .to_text = own->aff == AFF_TEXT && fb == -1};
}

static void add_keys(const Scan *sc, int k, const Expr *w, Keys *ks) {
    if (!w) return;
    if (w->kind == EX_BETWEEN && !w->negated && !w->rown) {
        add_key(sc, k, w, w->a, w->b, ON_LOW, false, ks);
        add_key(sc, k, w, w->a, w->c, ON_HIGH, false, ks);
        return;
    }
    if (w->kind != EX_BINARY) return;
    if (w->op == OP_AND) {
        add_keys(sc, k, w->a, ks);
        add_keys(sc, k, w->b, ks);
    } else if (w->op == OP_EQ) {
        add_key(sc, k, w, w->a, w->b, ON_EQUAL, false, ks);
        add_key(sc, k, w, w->b, w->a, ON_EQUAL, false, ks);
    } else if (w->op >= OP_LT && w->op <= OP_GE) {
        const bool less = w->op == OP_LT || w->op == OP_LE, strict = w->op == OP_LT || w->op == OP_GT;
        add_key(sc, k, w, w->a, w->b, less ? ON_HIGH : ON_LOW, strict, ks);
        add_key(sc, k, w, w->b, w->a, less ? ON_LOW : ON_HIGH, strict, ks);
    }
}

/* The first key for column col (used so), keys on columns of enclosing
 * queries or constants count as any other. */
static const Key *key_on(const Keys *ks, int col, KeyUse use) {
    for (int i = 0; i < ks->n; i++) {
        if (ks->at[i].col == col && ks->at[i].use == use) return &ks->at[i];
    }
    return NULL;
}

KeyedLevel *keyed_level_find(Scan *sc, int k, const Expr *where, int col) {
    const SourceList *sl = sc->sl;
    const Table *t = sl->src[k].t;
    if (t->auto_index || t->gen || t->stream) return NULL;
    Keys ks;
    ks.n = 0;
    for (int j = 1; j < sl->n; j++) add_keys(sc, k, access_cond(sc, where, k, j), &ks);
    add_keys(sc, k, access_cond(sc, where, k, 0), &ks);
    if (!sc->fills[k]) add_keys(sc, k, sc->derived, &ks);
    KeyedLevel best = {.k = NULL};
    int score = 2; /* (one column alone is found without this) */
    const size_t nk = t->keys.len, all = nk + t->indexes.len;
    for (size_t i = 0; i < all; i++) {
        const TableKey *key = i < nk ? &t->keys.items[i] : &t->indexes.items[i - nk];
        KeyedLevel x = {.k = key};
        for (const Key *q; x.n < key->n && x.n < WIDE && !key_coll(t, key, x.n) && (q = key_on(&ks, key->cols[x.n], ON_EQUAL)); x.n++) x.eq[x.n] = *q;
        if (!x.n) continue;
        if (x.n < key->n && !key_coll(t, key, x.n)) {
            const Key *lo = key_on(&ks, key->cols[x.n], ON_LOW), *hi = key_on(&ks, key->cols[x.n], ON_HIGH);
            if (lo) x.lo = *lo;
            if (hi) x.hi = *hi;
        }
        /* a unique key in full, then more columns, then bounds; one that needs its first column alone if that is not col */
        const int s = i < nk && x.n == key->n ? 1000 : 4 * x.n + (x.lo.e != NULL) + (x.hi.e != NULL) - 2 * (x.n == 1 && !x.lo.e && !x.hi.e && key->cols[0] == col);
        if (s > score) best = x, score = s;
    }
    if (!best.k || (best.n == 1 && !best.lo.e && !best.hi.e && best.k->cols[0] == col)) return NULL;
    KeyedLevel *p = arena_alloc(sc->ctx->arena, sizeof *p);
    *p = best;
    return p;
}

/* The value of q now; false if it fails (the condition reports it). */
static bool value_now(Scan *sc, const Key *q, Value *v) {
    EvalCtx *ctx = sc->ctx;
    if (q->e->kind == EX_COLUMN && q->e->depth == 0) {
        *v = sc->wide[q->e->col];
    } else {
        DbError *saved = ctx->err, scratch = {0};
        ctx->err = &scratch;
        const bool ok = eval_expr(ctx, q->e, v);
        ctx->err = saved;
        if (!ok) return false;
    }
    if (q->to_num && v->type == VT_TEXT) *v = apply_affinity(ctx->arena, *v, AFF_NUMERIC);
    else if (q->to_text) *v = apply_affinity(ctx->arena, *v, AFF_TEXT);
    return true;
}

bool keyed_level_rows(Scan *sc, int k, KeyedLevel *p, const uint32_t **list, size_t *n) {
    static const uint32_t none = 0;
    Value eq[WIDE], lo, hi;
    *list = &none;
    *n = 0;
    for (int i = 0; i < p->n; i++) {
        if (!value_now(sc, &p->eq[i], &eq[i])) return false;
        if (eq[i].type == VT_NULL) return true; /* equal to nothing */
    }
    KeyProbe q = {.eq = eq, .neq = p->n, .lo_strict = p->lo.strict, .hi_strict = p->hi.strict};
    if (p->lo.e && !value_now(sc, &p->lo, &lo)) return false;
    if (p->hi.e && !value_now(sc, &p->hi, &hi)) return false;
    if (p->lo.e) q.lo = &lo;
    if (p->hi.e) q.hi = &hi;
    return colidx_find(sc->sl->src[k].t, p->k, &q, sc->ctx->arena, list, n);
}

uint32_t keyed_level_bits(const Scan *sc, const KeyedLevel *p) {
    uint32_t bits = 0;
    for (int i = 0; i < p->n; i++) bits |= access_term_bit(sc, p->eq[i].term);
    return bits;
}

void keyed_level_note(Scan *sc, int k, const KeyedLevel *p, const char *outer) {
    const Source *src = &sc->sl->src[k];
    char ix[160];
    colidx_describe_key(src->t, p->k, ix, sizeof ix);
    StrBuf sb = {0};
    for (int i = 0; i < p->n; i++) sb_printf(&sb, "%s%s=?", i ? " AND " : "", src->t->cols[p->k->cols[i]].name);
    if (p->lo.e) sb_printf(&sb, " AND %s>?", src->t->cols[p->lo.col].name);
    if (p->hi.e) sb_printf(&sb, " AND %s<?", src->t->cols[p->hi.col].name);
    plan_note(sc->ctx->db, "%sSEARCH %s USING %s (%s)", outer, src->name, ix, sb_cstr(&sb));
    sb_free(&sb);
}
