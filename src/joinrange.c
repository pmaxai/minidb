/* A join level whose rows lie between values of the levels before it: ON
 * o.id BETWEEN c.id AND c.id + 3, e.at >= s.start AND e.at < s.end. Found
 * as a span of rowids, through an index on the column, or, with a bound
 * on both sides and no index, through one sorted for it (its rows then
 * come in the table's order, as from the scan it replaces). */
#include "joinrange.h"
#include "colindex.h"

#include <stdlib.h>
#include <string.h>

typedef struct Bound {
    const Expr *key; /* NULL: none */
    const Expr *term;
    bool strict, to_num, to_text; /* (the conversions as the comparison makes them) */
} Bound;

struct RangeLevel {
    int col;        /* ncols or the INTEGER PRIMARY KEY: rowids */
    bool rowid;
    bool automatic; /* the index is ours */
    Bound lo, hi;
    uint32_t *list; /* automatic: the last round's rows, cap have room */
    size_t cap;
};

enum { MOST = 8, INDEX_MIN = ROWS_FROM(256) };

typedef struct Finding {
    const Scan *sc;
    int k, n;
    RangeLevel at[MOST]; /* a column each */
} Finding;

static bool num_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

/* own <op> key, own a column of level k, key of the levels before. */
static void add(Finding *f, const Expr *own, OpKind op, const Expr *key, const Expr *term) {
    const SourceList *sl = f->sc->sl;
    const Table *t = sl->src[f->k].t;
    const int col = access_level_col(sl, f->k, own);
    if (col < 0 || key->konst || !access_key_ok(sl, f->sc->lvl, f->k, key)) return;
    const bool rowid = col == t->ncols || col == t->ipk;
    if (term->coll && !rowid) return; /* (indexes are in BINARY order) */
    const int fa = rowid ? AFF_INTEGER : own->aff, fb = access_expr_aff(key);
    if (access_conv_col(fa, key)) return;
    int i = 0;
    while (i < f->n && (rowid ? !f->at[i].rowid : f->at[i].col != col)) i++;
    if (i == MOST) return;
    RangeLevel *r = &f->at[i];
    if (i == f->n) *r = (RangeLevel){.col = col, .rowid = rowid}, f->n++;
    Bound *b = op == OP_GT || op == OP_GE ? &r->lo : &r->hi;
    if (!b->key) *b = (Bound){key, term, op == OP_GT || op == OP_LT, num_aff(fa) && !num_aff(fb), fa == AFF_TEXT && fb == -1};
}

static OpKind turned(OpKind op) { return op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : OP_LE; }

static void find(Finding *f, const Expr *w) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        find(f, w->a);
        find(f, w->b);
    } else if (w->kind == EX_BINARY && w->op >= OP_LT && w->op <= OP_GE && !w->rown) {
        add(f, w->a, w->op, w->b, w);
        add(f, w->b, turned(w->op), w->a, w);
    } else if (w->kind == EX_BETWEEN && !w->negated && !w->rown) {
        add(f, w->a, OP_GE, w->b, w);
        add(f, w->a, OP_LE, w->c, w);
        add(f, w->b, OP_LE, w->a, w);
        add(f, w->c, OP_GE, w->a, w);
    }
}

/* (alone: a condition that is the only one looked at, NULL: all.) */
static RangeLevel *find_level(Scan *sc, int k, const Expr *where, const Expr *alone) {
    Table *t = sc->sl->src[k].t;
    if (t->gen || t->stream || t->rows.len < ROWS_FROM(16)) return NULL;
    Finding f = {.sc = sc, .k = k};
    for (int j = 1; j < sc->sl->n && !alone; j++) find(&f, access_cond(sc, where, k, j));
    find(&f, alone ? alone : access_cond(sc, where, k, 0));
    int best = -1, most = 0;
    for (int i = 0; i < f.n; i++) {
        RangeLevel *r = &f.at[i];
        const bool both = r->lo.key && r->hi.key, have = r->rowid || colidx_covers(t, r->col);
        if (!have && (!both || t->rows.len < INDEX_MIN)) continue;
        const int score = 1 + 4 * both + 2 * have + r->rowid;
        if (score > most) most = score, best = i;
    }
    if (best < 0) return NULL;
    RangeLevel *r = arena_alloc(sc->ctx->arena, sizeof *r);
    *r = f.at[best];
    if (!r->rowid) {
        if (!colidx_covers(t, r->col)) colidx_auto_add(t, r->col);
        r->automatic = !colidx_of(t, r->col);
    }
    return r;
}

RangeLevel *range_level_find(Scan *sc, int k, const Expr *where) { return find_level(sc, k, where, NULL); }

RangeLevel *range_level_for(Scan *sc, int k, const Expr *w) { return find_level(sc, k, NULL, w); }

static bool whole(const Bound *b, const Expr *term) { return b->key && b->term == term; }

uint32_t range_level_bits(const Scan *sc, const RangeLevel *r) {
    uint32_t bits = 0;
    for (int side = 0; side < 2; side++) {
        const Bound *b = side ? &r->hi : &r->lo;
        /* a BETWEEN holds if both its sides are looked up */
        if (b->key && (b->term->kind != EX_BETWEEN || (whole(&r->lo, b->term) && whole(&r->hi, b->term)))) bits |= access_term_bit(sc, b->term);
    }
    return bits;
}

bool range_level_by_rowid(const RangeLevel *r) { return r->rowid; }

bool range_level_one_side(const RangeLevel *r) { return r->rowid && !(r->lo.key && r->hi.key); }

/* 1: *v is the bound's value, 0: it is NULL, -1: an error. */
static int value_of(Scan *sc, const Bound *b, Value *v) {
    EvalCtx *ctx = sc->ctx;
    if (!eval_quiet(ctx, b->key, v)) return -1;
    if (b->to_num && v->type == VT_TEXT) *v = apply_affinity(ctx->arena, *v, AFF_NUMERIC);
    else if (b->to_text) *v = apply_affinity(ctx->arena, *v, AFF_TEXT);
    return v->type != VT_NULL;
}

/* The rows that are NULL in col come first in its index, and are below
 * nothing. */
static void skip_nulls(const Table *t, int col, RangeRows *out) {
    size_t a = 0, b = out->n;
    while (a < b) {
        const size_t mid = a + (b - a) / 2;
        if (t->rows.items[out->list[mid]]->vals[col].type == VT_NULL) a = mid + 1;
        else b = mid;
    }
    out->list += a;
    out->n -= a;
}

RangeRows range_level_rows(Scan *sc, int k, RangeLevel *r) {
    Table *t = sc->sl->src[k].t;
    RangeRows out = {.how = RANGE_LIST};
    Value v[2];
    const Value *lo = NULL, *hi = NULL;
    for (int side = 0; side < 2; side++) {
        const Bound *b = side ? &r->hi : &r->lo;
        if (!b->key) continue;
        const int is = value_of(sc, b, &v[side]);
        if (is < 0) return (RangeRows){.how = RANGE_UNKNOWN}; /* (ON or WHERE reports it) */
        if (!is) return out;
        *(side ? &hi : &lo) = &v[side];
    }
    if (r->rowid) {
        out.how = colidx_rowid_span(t, lo, r->lo.strict, hi, r->hi.strict, &out.from, &out.to) ? RANGE_SPAN : RANGE_UNKNOWN;
        return out;
    }
    if (!colidx_range(t, r->col, lo, r->lo.strict, hi, r->hi.strict, sc->ctx->arena, &out.list, &out.n)) return (RangeRows){.how = RANGE_UNKNOWN};
    if (!lo) skip_nulls(t, r->col, &out);
    if (!r->automatic || out.n < 2) return out;
    if (out.n > t->rows.len / 8) return (RangeRows){.how = RANGE_UNKNOWN}; /* (sorting them costs more than testing all) */
    if (out.n > r->cap) {
        r->cap = out.n + out.n / 2 + 64;
        r->list = arena_alloc_raw(sc->ctx->arena, sizeof *r->list * r->cap);
    }
    memcpy(r->list, out.list, sizeof *r->list * out.n);
    u32_sort(r->list, out.n);
    out.list = r->list;
    return out;
}

void range_level_note(const Scan *sc, int k, const RangeLevel *r, const char *before) {
    const Source *s = &sc->sl->src[k];
    char ix[160] = "INTEGER PRIMARY KEY";
    if (!r->rowid) colidx_describe(s->t, r->col, ix, sizeof ix);
    const char *c = r->rowid ? "rowid" : s->t->cols[r->col].name;
    if (r->lo.key && r->hi.key) plan_note(sc->ctx->db, "%sSEARCH %s USING %s (%s>? AND %s<?)", before, s->name, ix, c, c);
    else plan_note(sc->ctx->db, "%sSEARCH %s USING %s (%s%c?)", before, s->name, ix, c, r->lo.key ? '>' : '<');
}
