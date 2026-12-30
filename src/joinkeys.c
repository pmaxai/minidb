#include "joinkeys.h"

#include <stdio.h>
#include <string.h>

#include "colspans.h"
#include "narrow_int.h"
#include "xvals.h"

typedef enum { ON_EQUAL, ON_LOW, ON_HIGH } KeyUse;

/* The other side of a condition on a column of the level's table (or an
 * expression of its columns). */
typedef struct {
    KeyUse use;
    int col;              /* ROWID; EXPRESSION: own */
    const Expr *own;
    int coll;
    const Expr *e, *term;
    bool strict, to_num, to_text; /* converted as the comparison does */
    int converts;         /* values of its own side that it converts (XV_…) */
} Key;

enum { KEYS = 24, WIDE = 16, ROWID = -1, EXPRESSION = -2 };

struct KeyedLevel {
    const TableKey *k;    /* an index of the table's columns, or */
    const XPath *xp;      /* … one with values of its own */
    int nitems;
    int n;                /* its first items are equal to eq[0..n) */
    ColFinder finder;
    Key eq[WIDE], lo, hi; /* and the next (after the last: the rowid) lies between lo and hi (e NULL: no bound) */
};

typedef struct {
    Key at[KEYS];
    int n;
} Keys;

static bool num_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

/* exprs: there are indexes on expressions, or with other collations. */
static void add_key(const Scan *sc, int k, const Expr *w, const Expr *own, const Expr *other, KeyUse use, bool strict, bool exprs, Keys *ks) {
    const Table *t = sc->sl->src[k].t;
    while (own->kind == EX_COLLATE) own = own->a;
    int col = access_level_col(sc->sl, k, own);
    if (ks->n == KEYS) return;
    if (col >= 0 && (col == t->ncols || col == t->ipk)) {
        if (use == ON_EQUAL) return; /* (found by the rowid itself) */
        col = ROWID;
    } else if (col < 0) {
        if (!exprs || own->kind == EX_COLUMN || own->konst || narrow_fixed(own) || !access_local_to(sc->sl, k, own)) return;
        col = EXPRESSION;
    }
    if (!access_key_ok(sc->sl, sc->lvl, k, other)) return;
    const int aff = expr_affinity_of(own), fb = expr_affinity_of(other);
    ks->at[ks->n++] = (Key){.use = use, .col = col, .own = own, .coll = w->coll, .e = other, .term = w, .strict = strict,
                            .to_num = num_aff(aff) != num_aff(fb), .to_text = (aff == AFF_TEXT && fb == -1) || (aff == -1 && fb == AFF_TEXT),
                            .converts = narrow_converts(other, aff)};
}

static void add_keys(const Scan *sc, int k, const Expr *w, bool exprs, Keys *ks) {
    if (!w) return;
    if (w->kind == EX_BETWEEN && !w->negated && !w->rown && w->coll_lo == w->coll_hi) {
        add_key(sc, k, w, w->a, w->b, ON_LOW, false, exprs, ks);
        add_key(sc, k, w, w->a, w->c, ON_HIGH, false, exprs, ks);
        return;
    }
    if (w->kind != EX_BINARY) return;
    if (w->op == OP_AND) {
        add_keys(sc, k, w->a, exprs, ks);
        add_keys(sc, k, w->b, exprs, ks);
    } else if (w->op == OP_EQ) {
        add_key(sc, k, w, w->a, w->b, ON_EQUAL, false, exprs, ks);
        add_key(sc, k, w, w->b, w->a, ON_EQUAL, false, exprs, ks);
    } else if (w->op >= OP_LT && w->op <= OP_GE) {
        const bool less = w->op == OP_LT || w->op == OP_LE, strict = w->op == OP_LT || w->op == OP_GT;
        add_key(sc, k, w, w->a, w->b, less ? ON_HIGH : ON_LOW, strict, exprs, ks);
        add_key(sc, k, w, w->b, w->a, less ? ON_LOW : ON_HIGH, strict, exprs, ks);
    }
}

/* The first key for item j of index x (used so; after the last: for the
 * rowid); keys that are columns of enclosing queries or constants count as
 * any other. */
static const Key *key_on(const Scan *sc, int k, const Keys *ks, const KeyedLevel *x, int j, KeyUse use) {
    const Table *t = sc->sl->src[k].t;
    if (j == x->nitems) {
        for (int i = 0; i < ks->n; i++) {
            if (ks->at[i].use == use && ks->at[i].col == ROWID) return &ks->at[i];
        }
        return NULL;
    }
    const int coll = x->xp ? x->xp->coll[j] : key_coll(t, x->k, j);
    const Expr *item = x->xp ? x->xp->e[j] : NULL;
    if (!x->xp && coll) return NULL; /* (column indexes are in BINARY order) */
    for (int i = 0; i < ks->n; i++) {
        const Key *q = &ks->at[i];
        if (q->use != use || q->coll != coll) continue;
        if (!item ? q->col == x->k->cols[j] && !q->converts
                  : item->kind == EX_COLUMN ? q->col == item->col : q->col == EXPRESSION && xpath_same(q->own, item, sc->sl->src[k].base)) {
            return q;
        }
    }
    return NULL;
}

/* Does the ON or WHERE of level k imply p, the condition of a partial index
 * (as ixpick.c implied; without its OR and NOT NULL)? */
static bool on_implies(Scan *sc, int k, const Expr *where, const Expr *p) {
    if (p->kind == EX_BINARY && p->op == OP_AND) return on_implies(sc, k, where, p->a) && on_implies(sc, k, where, p->b);
    for (int j = 0; j < sc->sl->n; j++) {
        const Expr *w[AND_TERMS];
        const int n = narrow_terms(access_cond(sc, where, k, j), w, 0);
        for (int i = 0; i < n; i++) {
            if (xpath_same(w[i], p, sc->sl->src[k].base)) return true;
        }
    }
    return false;
}

/* What the keys do for index x. */
static int usage(Scan *sc, int k, const Keys *ks, KeyedLevel *x, bool unique) {
    for (const Key *q; x->n < x->nitems && x->n < WIDE - 1 && (q = key_on(sc, k, ks, x, x->n, ON_EQUAL)); x->n++) x->eq[x->n] = *q;
    if (!x->n) return 0;
    if (x->n < x->nitems || !unique) {
        const Key *lo = key_on(sc, k, ks, x, x->n, ON_LOW), *hi = key_on(sc, k, ks, x, x->n, ON_HIGH);
        if (lo) x->lo = *lo;
        if (hi) x->hi = *hi;
    }
    /* a unique key in full, then more columns, then bounds */
    return unique && x->n == x->nitems ? 1000 : 4 * x->n + (x->lo.e != NULL) + (x->hi.e != NULL);
}

/* The value table of x can be used: it is there, and has none of the
 * values that the comparisons would convert. */
static bool values_fit(Scan *sc, Table *t, const KeyedLevel *x) {
    if (!x->xp) return true;
    if (!xvals_table(sc->ctx->db, t, x->xp) && !xvals_table(sc->ctx->db, t, x->xp)) return false; /* (the second want makes it) */
    for (int i = 0; i < x->n; i++) {
        if (x->eq[i].converts && xvals_have(t, x->xp, i, x->eq[i].converts)) return false;
    }
    const int more = x->lo.converts | x->hi.converts;
    return !more || !xvals_have(t, x->xp, x->n, more);
}

/* (alone: a condition that is the only one looked at, NULL: all.) */
static KeyedLevel *find_level(Scan *sc, int k, const Expr *where, const Expr *alone, int col) {
    const SourceList *sl = sc->sl;
    Table *t = sl->src[k].t;
    if (t->auto_index || t->gen || t->stream) return NULL;
    int nxp;
    const XPath *xp = xpaths_of(sc->ctx->db, t, &nxp);
    const size_t nk = t->keys.len, all = nk + t->indexes.len;
    if (!all && !nxp) return NULL;
    Keys ks;
    ks.n = 0;
    for (int j = 1; j < sl->n && !alone; j++) add_keys(sc, k, access_cond(sc, where, k, j), nxp > 0, &ks);
    add_keys(sc, k, alone ? alone : access_cond(sc, where, k, 0), nxp > 0, &ks);
    if (!sc->fills[k] && !alone) add_keys(sc, k, sc->derived, nxp > 0, &ks);
    KeyedLevel best = {.k = NULL};
    int score = col < 0 ? 0 : 4; /* (one column alone is found without this) */
    for (size_t i = 0; i < all && ks.n; i++) {
        const TableKey *key = i < nk ? &t->keys.items[i] : &t->indexes.items[i - nk];
        KeyedLevel x = {.k = key, .nitems = key->n};
        const int s = usage(sc, k, &ks, &x, i < nk);
        if (s > score) best = x, score = s;
    }
    for (int i = 0; i < nxp && ks.n; i++) {
        KeyedLevel x = {.xp = &xp[i], .nitems = xp[i].n};
        const int s = usage(sc, k, &ks, &x, xp[i].unique);
        if (s > score && (!xp[i].where || !alone) && (!xp[i].where || on_implies(sc, k, where, xp[i].where)) && values_fit(sc, t, &x)) best = x, score = s;
    }
    if (!best.n) return NULL;
    KeyedLevel *p = arena_alloc(sc->ctx->arena, sizeof *p);
    *p = best;
    return p;
}

KeyedLevel *keyed_level_find(Scan *sc, int k, const Expr *where, int col) { return find_level(sc, k, where, NULL, col); }

KeyedLevel *keyed_level_for(Scan *sc, int k, const Expr *w, int col) { return find_level(sc, k, NULL, w, col); }

/* The value of q now; false if it fails (the condition reports it). */
static bool value_now(Scan *sc, const Key *q, Value *v) {
    EvalCtx *ctx = sc->ctx;
    if (q->e->kind == EX_COLUMN && q->e->depth == 0) {
        *v = sc->wide[q->e->col];
    } else if (!eval_quiet(ctx, q->e, v)) {
        return false;
    }
    if (q->to_num && v->type == VT_TEXT) *v = apply_affinity(ctx->arena, *v, AFF_NUMERIC);
    else if (q->to_text) *v = apply_affinity(ctx->arena, *v, AFF_TEXT);
    *v = value_coll_key(ctx->arena, *v, q->coll);
    return true;
}

bool keyed_level_rows(Scan *sc, int k, KeyedLevel *p, const uint32_t **list, size_t *n) {
    static const uint32_t none = 0;
    Table *t = sc->sl->src[k].t, *v = p->xp ? xvals_table(sc->ctx->db, t, p->xp) : t;
    Value vals[WIDE], *eq = vals, lo, hi;
    *list = &none;
    *n = 0;
    if (!v) return false;
    const bool partial = p->xp && p->xp->where;
    if (partial) *eq++ = v_int(1);
    for (int i = 0; i < p->n; i++) {
        if (!value_now(sc, &p->eq[i], &eq[i])) return false;
        if (eq[i].type == VT_NULL) return true; /* equal to nothing */
    }
    KeyProbe q = {.eq = vals, .neq = p->n, .lo_strict = p->lo.strict, .hi_strict = p->hi.strict};
    if (p->lo.e && !value_now(sc, &p->lo, &lo)) return false;
    if (p->hi.e && !value_now(sc, &p->hi, &hi)) return false;
    q.neq += partial;
    if (p->lo.e) q.lo = &lo;
    if (p->hi.e) q.hi = &hi;
    if (p->xp) return colidx_find(v, &v->indexes.items[0], &q, sc->ctx->arena, list, n);
    return colfinder_find(&p->finder, t, p->k, &q, sc->ctx->arena, sc->ctx->arena, list, n);
}

const Expr *keyed_level_first(const KeyedLevel *p) { return p->k && p->n ? p->eq[0].e : NULL; }

bool keyed_level_fixed(const KeyedLevel *p) {
    for (int i = 0; i < p->n; i++) {
        if (!p->eq[i].e->konst) return false;
    }
    return (!p->lo.e || p->lo.e->konst) && (!p->hi.e || p->hi.e->konst);
}

uint32_t keyed_level_bits(const Scan *sc, const KeyedLevel *p) {
    uint32_t bits = 0;
    for (int i = 0; i < p->n; i++) bits |= access_term_bit(sc, p->eq[i].term);
    const Expr *lo = p->lo.e ? p->lo.term : NULL, *hi = p->hi.e ? p->hi.term : NULL;
    if (lo && (lo->kind != EX_BETWEEN || lo == hi)) bits |= access_term_bit(sc, lo); /* (a BETWEEN holds if both its sides are looked up) */
    if (hi && (hi->kind != EX_BETWEEN || lo == hi)) bits |= access_term_bit(sc, hi);
    return bits;
}

static const char *item_name(const Table *t, const KeyedLevel *p, int j) {
    if (j == p->nitems) return "rowid";
    if (!p->xp) return t->cols[p->k->cols[j]].name;
    return p->xp->e[j]->kind == EX_COLUMN ? t->cols[p->xp->e[j]->col].name : "<expr>";
}

void keyed_level_describe(const Scan *sc, int k, const KeyedLevel *p, char *buf, size_t size) {
    const Source *src = &sc->sl->src[k];
    char ix[160];
    if (p->xp && !p->xp->key) snprintf(ix, sizeof ix, "INDEX %s", p->xp->name);
    else colidx_describe_key(src->t, p->xp ? p->xp->key : p->k, ix, sizeof ix);
    StrBuf sb = {0};
    for (int i = 0; i < p->n; i++) sb_printf(&sb, "%s%s=?", i ? " AND " : "", item_name(src->t, p, i));
    if (p->lo.e) sb_printf(&sb, " AND %s>?", item_name(src->t, p, p->n));
    if (p->hi.e) sb_printf(&sb, " AND %s<?", item_name(src->t, p, p->n));
    snprintf(buf, size, "%s (%s)", ix, sb_cstr(&sb));
    sb_free(&sb);
}

void keyed_level_note(Scan *sc, int k, const KeyedLevel *p, const char *outer) {
    char how[400];
    keyed_level_describe(sc, k, p, how, sizeof how);
    plan_note(sc->ctx->db, "%sSEARCH %s USING %s", outer, sc->sl->src[k].name, how);
}
