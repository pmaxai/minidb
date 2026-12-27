/* Conditions of a join level tested on the rows it found: see joinbounds.h. */
#include "joinbounds.h"

#include <math.h>
#include <string.h>

#include "colcache.h"
#include "functions.h"
#include "narrow_int.h"

enum { MOST = 8, FEW = 2 /* rows: they are tested as ever */, SHARE = 8 /* of the table's rows, tested by reading them: then by the copies */ };

typedef struct Bound {
    int col;              /* of the level's table; ncols: the rowid */
    OpKind op;            /* own <op> key */
    const Expr *key, *term;
    bool to_num, to_text; /* the key's value is converted, as the comparison does */
    ColView own;          /* the column's copy, once there (kind NULL: not) */
} Bound;

struct LevelBounds {
    int n;
    Bound at[MOST];
    size_t tested;        /* rows so far */
    uint64_t version;     /* the table's, of which the copies are */
    bool copied;
    uint32_t *rows;       /* this round's, room for so many */
    size_t room;
};

/* What passes: numbers and first bytes of texts between two each. */
typedef struct Test {
    int64_t ilo, ihi;
    double rlo, rhi;
    uint64_t tlo, thi; /* (those equal at an end may pass) */
    bool turned;       /* numbers that are not between them */
    bool numbers;      /* what is asked of: numbers, else texts; of the others nothing is known */
} Test;

/* ---- which conditions ---- */

static bool num_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

static OpKind turned(OpKind op) { return op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : op == OP_GE ? OP_LE : op; }

static void add(const Scan *sc, int k, const Expr *own, OpKind op, const Expr *key, int coll, const Expr *term, LevelBounds *b) {
    const Table *t = sc->sl->src[k].t;
    const int col = access_level_col(sc->sl, k, own);
    if (b->n == MOST || col < 0 || coll || key->konst || (col < t->ncols && t->cols[col].vec_dims > 0) || !access_key_ok(sc->sl, sc->lvl, k, key)) return;
    const int aff = col == t->ncols || col == t->ipk ? AFF_INTEGER : own->aff, other = expr_affinity_of(key);
    if (narrow_converts(key, aff)) return;
    b->at[b->n++] = (Bound){.col = col == t->ipk ? t->ncols : col, .op = op, .key = key, .term = term, .to_num = num_aff(aff) && !num_aff(other), .to_text = aff == AFF_TEXT && other == -1};
}

/* Is w what p looks up already? */
static bool looked_up(const Scan *sc, const LevelPath *p, const Expr *w) {
    if (p->kind == LP_HASH) return w->kind == EX_BINARY && w->op == OP_EQ;
    const uint32_t bits = p->keyed ? keyed_level_bits(sc, p->keyed) : p->kind == LP_RANGE ? range_level_bits(sc, p->range) : 0;
    return w == p->term || (bits & access_term_bit(sc, w));
}

static void find(const Scan *sc, int k, const Expr *w, const LevelPath *p, LevelBounds *b) {
    if (!w || w->rown || w->negated) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        find(sc, k, w->a, p, b);
        find(sc, k, w->b, p, b);
    } else if (looked_up(sc, p, w)) {
        return;
    } else if (w->kind == EX_BINARY && (w->op == OP_EQ || w->op == OP_NE || (w->op >= OP_LT && w->op <= OP_GE))) {
        add(sc, k, w->a, w->op, w->b, w->coll, w, b);
        add(sc, k, w->b, turned(w->op), w->a, w->coll, w, b);
    } else if (w->kind == EX_BETWEEN) {
        add(sc, k, w->a, OP_GE, w->b, w->coll_lo, w, b);
        add(sc, k, w->a, OP_LE, w->c, w->coll_hi, w, b);
        add(sc, k, w->b, OP_LE, w->a, w->coll_lo, w, b);
        add(sc, k, w->c, OP_GE, w->a, w->coll_hi, w, b);
    }
}

LevelBounds *level_bounds_find(Scan *sc, int k, const Expr *where, const LevelPath *p) {
    const Table *t = sc->sl->src[k].t;
    if (p->kind == LP_ROWID || p->kind == LP_NEAR || p->kind == LP_MATCH || t->gen || t->stream || t->rows.len < FEW) return NULL;
    LevelBounds b = {0};
    for (int j = 1; j < sc->sl->n; j++) find(sc, k, access_cond(sc, where, k, j), p, &b);
    find(sc, k, access_cond(sc, where, k, 0), p, &b);
    if (!b.n) return NULL;
    LevelBounds *o = arena_alloc(sc->ctx->arena, sizeof *o);
    *o = b;
    return o;
}

uint32_t level_bounds_bits(const Scan *sc, const LevelBounds *b) {
    uint32_t bits = 0;
    for (int i = 0; i < b->n; i++) {
        const Expr *w = b->at[i].term;
        int parts = 0; /* (a BETWEEN holds if both of its do) */
        for (int j = 0; j < b->n; j++) parts += b->at[j].term == w;
        if (w->kind != EX_BETWEEN || parts == 2) bits |= access_term_bit(sc, w);
    }
    return bits;
}

/* ---- the tests of a round ---- */

/* The integers x with x <op> r (NE: those equal to it); r is one itself or
 * well inside their range. */
static void whole(Test *t, OpKind op, double r) {
    const int64_t down = (int64_t)floor(r), up = (int64_t)ceil(r);
    if (op != OP_GT && op != OP_GE) t->ihi = op == OP_LT ? up - 1 : down;
    if (op != OP_LT && op != OP_LE) t->ilo = op == OP_GT ? down + 1 : up;
}

/* v, which is no NULL: false: nothing can be said by it. */
static bool test_of(OpKind op, Value v, Test *t) {
    const bool below = op == OP_LT || op == OP_LE, above = op == OP_GT || op == OP_GE;
    *t = (Test){.ilo = INT64_MIN, .ihi = INT64_MAX, .rlo = -INFINITY, .rhi = INFINITY, .tlo = 0, .thi = UINT64_MAX, .turned = op == OP_NE, .numbers = v.type != VT_TEXT};
    if (v.type == VT_TEXT) {
        const uint64_t p = text_prefix(v.u.s, v.n);
        if (op == OP_NE) return false;
        if (!below) t->tlo = p;
        if (!above) t->thi = p;
        return true;
    }
    if (v.type == VT_INT) {
        const int64_t i = v.u.i;
        if (i > 1LL << 53 || i < -(1LL << 53)) return false;
        v = (Value){.type = VT_REAL, .u.r = (double)i};
    }
    if (v.type != VT_REAL || !(fabs(v.u.r) < 0x1p62)) return false;
    const double r = v.u.r;
    whole(t, op, r);
    if (!above) t->rhi = op == OP_LT ? nextafter(r, -INFINITY) : r;
    if (!below) t->rlo = op == OP_GT ? nextafter(r, INFINITY) : r;
    return true;
}

static inline bool may_pass(const Test *t, uint8_t kind, int64_t iv) {
    double r;
    switch (kind) {
    case 0: return false;
    case 1: return (iv >= t->ilo && iv <= t->ihi) != t->turned;
    case 2: memcpy(&r, &iv, sizeof r); return (r >= t->rlo && r <= t->rhi) != t->turned;
    case 4: return (uint64_t)iv >= t->tlo && (uint64_t)iv <= t->thi;
    default: return true;
    }
}

/* May a value that passes fail the condition itself? */
static inline bool undecided(const Test *t, uint8_t kind, int64_t iv) {
    return kind < 3 ? !t->numbers : kind == 3 || t->numbers || (uint64_t)iv == t->tlo || (uint64_t)iv == t->thi;
}

/* Of the n rows at from (NULL: from first on) those that may pass, to out;
 * *sure: false if one of them may still fail. */
static size_t keep(const Table *t, const Bound *b, const Test *test, const uint32_t *from, size_t first, size_t n, uint32_t *out, bool *sure) {
    size_t m = 0;
    bool any = false;
    for (size_t i = 0; i < n; i++) {
        const uint32_t at = from ? from[i] : (uint32_t)(first + i);
        uint8_t kind = 1;
        int64_t iv;
        if (b->own.kind) {
            kind = b->own.kind[at];
            iv = b->own.iv[at];
        } else {
            const Row *r = t->rows.items[at];
            if (b->col == t->ncols) iv = r->rowid;
            else kind = colcache_kind(r->vals[b->col], &iv);
        }
        const bool ok = may_pass(test, kind, iv);
        any |= ok & undecided(test, kind, iv);
        out[m] = at;
        m += ok;
    }
    *sure = *sure && !any;
    return m;
}

static void copies(Table *t, LevelBounds *b, size_t n) {
    if (b->copied && b->version != t->version) {
        for (int i = 0; i < b->n; i++) b->at[i].own = (ColView){0};
        return;
    }
    if (b->copied || (b->tested += n) < t->rows.len / SHARE || !colcache_on() || t->rows.len < ROWS_FROM(1024)) return;
    b->copied = true;
    b->version = t->version;
    for (int i = 0; i < b->n; i++) {
        if (b->at[i].col < t->ncols && (!colcache_view(t, b->at[i].col, &b->at[i].own) || b->at[i].own.n < t->rows.len)) b->at[i].own = (ColView){0};
    }
}

bool level_bounds_apply(Scan *sc, int k, LevelBounds *b, LevelPath *p) {
    Table *t = sc->sl->src[k].t;
    EvalCtx *ctx = sc->ctx;
    const uint32_t *from = p->mode == LM_LIST ? p->list : NULL;
    const size_t first = p->mode == LM_RANGE ? p->from : 0;
    size_t n = p->mode == LM_LIST ? p->n : p->mode == LM_RANGE ? p->to - p->from : t->rows.len;
    const size_t found = n;
    if (n < FEW) return !n;
    bool sure = true;
    copies(t, b, n);
    for (int i = 0; i < b->n && n; i++) {
        const Bound *w = &b->at[i];
        Test test;
        Value v;
        if (!eval_quiet(ctx, w->key, &v)) { /* (ON or WHERE reports it) */
            sure = false;
            continue;
        }
        if (w->to_num && v.type == VT_TEXT) v = apply_affinity(ctx->arena, v, AFF_NUMERIC);
        else if (w->to_text) v = apply_affinity(ctx->arena, v, AFF_TEXT);
        if (v.type == VT_NULL) {
            n = 0; /* (it compares with nothing) */
            break;
        }
        if (!test_of(w->op, v, &test)) {
            sure = false;
            continue;
        }
        if (n > b->room) b->rows = arena_alloc_raw(ctx->arena, sizeof *b->rows * (b->room = 2 * n));
        n = keep(t, w, &test, from, first, n, b->rows, &sure);
        from = b->rows;
    }
    if (n == found) return sure;
    p->mode = LM_LIST;
    p->list = b->rows;
    p->n = n;
    p->cut = true;
    return sure || !n;
}
