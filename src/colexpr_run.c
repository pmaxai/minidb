/* Expressions over the column copies, their values: see colexpr.h. */
#include "colexpr_int.h"

#include "distance.h"
#include "functions.h"
#include "threads.h"
#include "vecscan.h"

#include <math.h>
#include <string.h>

/* ---- a block of rows ---- */

typedef struct Run {
    EvalCtx *ctx;
    Table *t;
    const ColView *cols;
    size_t lo, n;
    const uint32_t *at; /* not NULL: the block is of these n rows, not lo … */
    uint8_t odd[CC_B]; /* rows whose value the loops cannot tell */
    bool any_odd;
} Run;

static inline double real_at(uint8_t k, int64_t v) {
    double d;
    if (k == 1) return (double)v;
    memcpy(&d, &v, sizeof d);
    return d;
}

static inline void put_real(double d, uint8_t *k, int64_t *v) {
    *k = isnan(d) ? 0 : 2;
    memcpy(v, &d, sizeof d);
}

/* One row of an operation on numbers (kinds 1 and 2), as eval.c's. */
static void one(NodeKind op, uint8_t ka, int64_t a, uint8_t kb, int64_t b, uint8_t *k, int64_t *v) {
    *v = 0;
    if (ka == 1 && kb == 1) {
        *k = 1;
        switch (op) {
        case EN_ADD: if (!__builtin_add_overflow(a, b, v)) return; break;
        case EN_SUB: if (!__builtin_sub_overflow(a, b, v)) return; break;
        case EN_MUL: if (!__builtin_mul_overflow(a, b, v)) return; break;
        default:
            if (b == 0) {
                *k = 0;
                return;
            }
            if (op == EN_MOD) {
                *v = b == -1 ? 0 : a % b;
                return;
            }
            if (b != -1 || a != INT64_MIN) {
                *v = a / b;
                return;
            }
        }
    }
    const double x = real_at(ka, a), y = real_at(kb, b);
    if (op == EN_DIV && y == 0) {
        *k = 0;
        return;
    }
    put_real(op == EN_ADD ? x + y : op == EN_SUB ? x - y : op == EN_MUL ? x * y : x / y, k, v);
}

/* Every row's kind is `kind`. */
static bool all_are(const uint8_t *k, size_t n, uint8_t kind) {
    uint8_t other = 0;
    for (size_t i = 0; i < n; i++) other |= k[i] ^ kind;
    return !other;
}

typedef double __attribute__((may_alias)) Real; /* a double in an array of ColView.iv */

/* The values as doubles (of kind 0: anything). */
static const Real *doubles_of(const uint8_t *k, const int64_t *v, size_t n, bool ints, Real *restrict room) {
    if (!ints) return (const Real *)v; /* (kinds 0 and 2) */
    const Real *d = (const Real *)v;
    for (size_t i = 0; i < n; i++) room[i] = k[i] == 1 ? (double)v[i] : d[i];
    return room;
}

/* a op b where in each row one at least is a real or NULL, as loops that the
 * compiler makes SIMD of, over few enough rows for the first cache. False:
 * not so. */
static bool operation_real(NodeKind op, const uint8_t *ka, const int64_t *a, const uint8_t *kb, const int64_t *b, uint8_t *restrict k, int64_t *restrict v, size_t n) {
    enum { PART = 512 };
    uint8_t top = 0, ia = 0, ib = 0;
    for (size_t i = 0; i < n; i++) {
        const uint8_t more = ka[i] > kb[i] ? ka[i] : kb[i];
        top = more > top ? more : top;
        ia |= ka[i];
        ib |= kb[i];
    }
    if (op == EN_MOD || top > 2 || (ia & ib & 1)) return false; /* (kind 1 has the lowest bit) */
    for (size_t lo = 0; lo < n; lo += PART) {
        const size_t m = n - lo < PART ? n - lo : PART;
        Real ra[PART], rb[PART], *restrict to = (Real *)(v + lo);
        const Real *x = doubles_of(ka + lo, a + lo, m, ia & 1, ra), *y = doubles_of(kb + lo, b + lo, m, ib & 1, rb);
        if (op == EN_ADD) for (size_t i = 0; i < m; i++) to[i] = x[i] + y[i];
        else if (op == EN_SUB) for (size_t i = 0; i < m; i++) to[i] = x[i] - y[i];
        else if (op == EN_MUL) for (size_t i = 0; i < m; i++) to[i] = x[i] * y[i];
        else for (size_t i = 0; i < m; i++) to[i] = y[i] == 0 ? NAN : x[i] / y[i];
        uint8_t all = 2;
        for (size_t i = 0; i < m; i++) {
            const uint8_t both = (uint8_t)((ka[lo + i] != 0) & (kb[lo + i] != 0)) * 2;
            k[lo + i] = both;
            all &= both;
        }
        for (size_t i = 0; i < m && !all; i++) v[lo + i] &= -(int64_t)(k[lo + i] != 0); /* (without a branch: some are NULL in no order) */
        double sum = 0;
        for (size_t i = 0; i < m; i++) sum = to[i] != to[i] ? 1 : sum;
        for (size_t i = 0; i < m && sum != 0; i++) {
            if (isnan(to[i])) k[lo + i] = 0, v[lo + i] = 0;
        }
    }
    return true;
}

static void operation(Run *r, NodeKind op, const uint8_t *ka, const int64_t *a, const uint8_t *kb, const int64_t *b, uint8_t *restrict k, int64_t *restrict v) {
    const size_t n = r->n;
    if ((op == EN_ADD || op == EN_SUB || op == EN_MUL) && all_are(ka, n, 1) && all_are(kb, n, 1)) {
        uint64_t far = 0; /* (numbers that might overflow) */
        const uint64_t edge = op == EN_MUL ? 1ull << 31 : 1ull << 62;
        for (size_t i = 0; i < n; i++) far |= (uint64_t)((uint64_t)a[i] + edge >= 2 * edge) | (uint64_t)((uint64_t)b[i] + edge >= 2 * edge);
        if (!far) {
            memset(k, 1, n);
            if (op == EN_ADD) for (size_t i = 0; i < n; i++) v[i] = a[i] + b[i];
            else if (op == EN_SUB) for (size_t i = 0; i < n; i++) v[i] = a[i] - b[i];
            else for (size_t i = 0; i < n; i++) v[i] = a[i] * b[i];
            return;
        }
    }
    if (operation_real(op, ka, a, kb, b, k, v, n)) return;
    for (size_t i = 0; i < n; i++) {
        if (!ka[i] || !kb[i]) {
            k[i] = 0;
            v[i] = 0;
        }
        if (ka[i] > 2 || kb[i] > 2 || (op == EN_MOD && (ka[i] == 2 || kb[i] == 2))) { /* (a text beside a NULL gives NULL, too) */
            r->odd[i] = 1;
            r->any_odd = true;
            k[i] = 0;
        } else if (ka[i] && kb[i]) {
            one(op, ka[i], a[i], kb[i], b[i], &k[i], &v[i]);
        }
    }
}

static inline bool holds(OpKind op, int c) {
    switch (op) {
    case OP_EQ: return c == 0;
    case OP_NE: return c != 0;
    case OP_LT: return c < 0;
    case OP_LE: return c <= 0;
    case OP_GT: return c > 0;
    default: return c >= 0;
    }
}

static inline Value number_at(uint8_t k, int64_t v) { return k == 1 ? v_int(v) : v_real(real_at(k, v)); }

static void comparison(Run *r, const ExprNode *n, const uint8_t *ka, const int64_t *a, const uint8_t *kb, const int64_t *b, uint8_t *restrict k, int64_t *restrict v) {
    const size_t m = r->n;
    if (all_are(ka, m, 1) && all_are(kb, m, 1)) {
        memset(k, 1, m);
        switch (n->op) {
        case OP_EQ: for (size_t i = 0; i < m; i++) v[i] = a[i] == b[i]; return;
        case OP_NE: for (size_t i = 0; i < m; i++) v[i] = a[i] != b[i]; return;
        case OP_LT: for (size_t i = 0; i < m; i++) v[i] = a[i] < b[i]; return;
        case OP_LE: for (size_t i = 0; i < m; i++) v[i] = a[i] <= b[i]; return;
        case OP_GT: for (size_t i = 0; i < m; i++) v[i] = a[i] > b[i]; return;
        default: for (size_t i = 0; i < m; i++) v[i] = a[i] >= b[i]; return;
        }
    }
    for (size_t i = 0; i < m; i++) {
        v[i] = 0;
        k[i] = ka[i] && kb[i];
        if (!k[i]) continue;
        if (ka[i] <= 2 && kb[i] <= 2) {
            v[i] = holds(n->op, value_compare(number_at(ka[i], a[i]), number_at(kb[i], b[i])));
        } else if (n->texts && ka[i] == 4 && kb[i] == 4 && a[i] != b[i]) { /* (their first 8 bytes) */
            v[i] = holds(n->op, (uint64_t)a[i] < (uint64_t)b[i] ? -1 : 1);
        } else {
            r->odd[i] = 1;
            r->any_odd = true;
        }
    }
}

/* Is a number true? 1, 0, -1 NULL; a text: its row is odd. */
static inline int truth(Run *r, size_t i, uint8_t k, int64_t v) {
    if (k > 2) r->odd[i] = 1, r->any_odd = true;
    return k == 1 ? v != 0 : k == 2 ? real_at(k, v) != 0 : -1;
}

/* Rows lo … hi - 1's distances; odd: those that have none to tell (another
 * kind or number of dimensions; NULL: such rows get the kind 3). */
typedef struct Distances {
    const Table *t;
    const ExprNode *n;
    size_t lo, hi, base;
    const uint32_t *ix; /* (NULL: all) rows ix[lo] … */
    uint8_t *k;
    int64_t *v;
} Distances;

static void *distances_run(void *arg) {
    enum { AHEAD_ROW = 24, AHEAD_VEC = 6 };
    const Distances *j = arg;
    const ExprNode *n = j->n;
    Row *const *rows = j->t->rows.items;
    const uint32_t *ix = j->ix;
    for (size_t x = j->lo; x < j->hi; x++) {
        const size_t p = ix ? ix[x] : x;
        if (x + AHEAD_ROW < j->hi) __builtin_prefetch(rows[ix ? ix[x + AHEAD_ROW] : x + AHEAD_ROW]);
        if (x + AHEAD_VEC < j->hi) {
            const Value *next = &rows[ix ? ix[x + AHEAD_VEC] : x + AHEAD_VEC]->vals[n->slot];
            for (size_t off = 0; next->type == VT_VECTOR && off < (size_t)next->n * sizeof(float); off += 64) __builtin_prefetch((const char *)next->u.v + off);
        }
        const Value *v = &rows[p]->vals[n->slot];
        const size_t i = p - j->base;
        double d = 0;
        j->v[i] = 0;
        j->k[i] = v->type == VT_NULL ? 0 : v->type == VT_VECTOR && v->n == n->q.n ? 2 : 3;
        if (j->k[i] != 2) continue;
        if (n->metric == 1) d = distance_l2(v->u.v, n->q.u.v, n->q.n);
        else if (!distance_cosine(v->u.v, n->q.u.v, n->q.n, &d)) d = NAN;
        put_real(d, &j->k[i], &j->v[i]);
    }
    return NULL;
}

/* All rows' distances at once, on all cores (of the m that ix lists, if it does). */
static void distances_of_all(EvalCtx *ctx, const Table *t, ExprNode *n, const uint32_t *ix, size_t m) {
    enum { MIN_PER_THREAD = 8192, MOST = 64 };
    if (!ix) m = t->rows.len;
    size_t nt = (size_t)threads_max() < m / MIN_PER_THREAD ? (size_t)threads_max() : m / MIN_PER_THREAD;
    nt = nt < 1 ? 1 : nt > MOST ? MOST : nt;
    Distances job[MOST];
    n->k = arena_alloc_raw(ctx->arena, t->rows.len + 1);
    n->v = arena_alloc_raw(ctx->arena, sizeof *n->v * (t->rows.len + 1));
    if (ix) memset(n->k, 0, t->rows.len);
    if (ix) memset(n->v, 0, sizeof *n->v * t->rows.len); /* (numbers that are none, as what was there might be, slow the loops down) */
    n->whole = true;
    (void)distance_method(); /* (before the threads read it) */
    for (size_t i = 0; i < nt; i++) job[i] = (Distances){t, n, m * i / nt, m * (i + 1) / nt, 0, ix, n->k, n->v};
    threads_run(job, sizeof *job, (int)nt, distances_run);
}

/* A column's values, or those there for all rows, of the rows r->at. */
static void gather(Run *r, ExprNode *n, const uint8_t **k, const int64_t **v) {
    const uint8_t *from = n->kind == EN_COL ? r->cols[n->slot].kind : n->k;
    const int64_t *fromv = n->kind == EN_COL ? r->cols[n->slot].iv : n->v;
    if (!n->near) {
        n->near = arena_alloc_raw(r->ctx->arena, CC_B);
        n->nearv = arena_alloc_raw(r->ctx->arena, sizeof *n->nearv * CC_B);
    }
    for (size_t i = 0; i < r->n; i++) {
        n->near[i] = from[r->at[i]];
        n->nearv[i] = fromv[r->at[i]];
        if (n->near[i] == 3 && n->kind == EN_DIST) r->odd[i] = 1, r->any_odd = true;
    }
    *k = n->near, *v = n->nearv;
}

static bool block(Run *r, const ExprNode *n, const uint8_t **k, const int64_t **v);

/* The condition's masks; what it does not decide is evaluated. */
static bool decide(Run *r, const ExprNode *n, uint8_t *yes, uint8_t *no) {
    uint8_t open[CC_B];
    if (coltree_masks(n->cond, n->cs, r->lo, r->n, yes, no, open)) return true;
    EvalCtx *ctx = r->ctx;
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    bool ok = true;
    for (size_t i = 0; i < r->n && ok; i++) {
        if (!open[i]) continue;
        const Row *row = r->t->rows.items[r->lo + i];
        ctx->row = row->vals;
        ctx->rowid = row->rowid;
        Value x;
        ok = eval_expr(ctx, n->w, &x);
        const int t = ok ? value_truth(x) : -1;
        yes[i] = t == 1;
        no[i] = t == 0;
    }
    *ctx = was;
    return ok;
}

static bool block(Run *r, const ExprNode *n, const uint8_t **k, const int64_t **v) {
    if (r->at && (n->kind == EN_COL || n->kind == EN_DIST)) {
        gather(r, (ExprNode *)n, k, v);
        return true;
    }
    if (n->kind == EN_COL) {
        *k = r->cols[n->slot].kind + r->lo;
        *v = r->cols[n->slot].iv + r->lo;
        return true;
    }
    *k = n->k;
    *v = n->v;
    if (n->kind == EN_CONST) return true;
    if (n->kind == EN_DIST) {
        if (n->whole) *k += r->lo, *v += r->lo;
        else distances_run(&(Distances){r->t, n, r->lo, r->lo + r->n, r->lo, NULL, n->k, n->v});
        for (size_t i = 0; i < r->n; i++) {
            if ((*k)[i] == 3) r->odd[i] = 1, r->any_odd = true;
        }
        return true;
    }
    const uint8_t *ka = NULL, *kb = NULL, *kc = NULL;
    const int64_t *a = NULL, *b = NULL, *c = NULL;
    if (n->a && !block(r, n->a, &ka, &a)) return false;
    if (n->b && !block(r, n->b, &kb, &b)) return false;
    if (n->c && !block(r, n->c, &kc, &c)) return false;
    uint8_t *restrict to = n->k, yes[CC_B], no[CC_B];
    int64_t *restrict out = n->v;
    switch (n->kind) {
    case EN_NEG:
        if (all_are(ka, r->n, 2)) {
            memset(to, 2, r->n);
            for (size_t i = 0; i < r->n; i++) out[i] = a[i] ^ INT64_MIN;
            return true;
        }
        for (size_t i = 0; i < r->n; i++) {
            to[i] = ka[i];
            if (ka[i] == 1 && a[i] != INT64_MIN) out[i] = -a[i];
            else if (ka[i]) put_real(-real_at(ka[i], a[i]), &to[i], &out[i]);
            if (ka[i] > 2) r->odd[i] = 1, r->any_odd = true;
        }
        return true;
    case EN_ABS:
        for (size_t i = 0; i < r->n; i++) {
            to[i] = ka[i];
            out[i] = a[i];
            if (ka[i] == 1) out[i] = a[i] < 0 && a[i] != INT64_MIN ? -a[i] : a[i];
            else if (ka[i] == 2) put_real(fabs(real_at(2, a[i])), &to[i], &out[i]);
            if (ka[i] > 2 || (ka[i] == 1 && a[i] == INT64_MIN)) r->odd[i] = 1, r->any_odd = true;
        }
        return true;
    case EN_CMP:
        comparison(r, n, ka, a, kb, b, to, out);
        return true;
    case EN_CALL: {
        DbError *was = r->ctx->err, scratch = {0};
        r->ctx->err = &scratch;
        for (size_t i = 0; i < r->n; i++) {
            const uint8_t kinds[3] = {ka[i], kb ? kb[i] : 0, kc ? kc[i] : 0};
            const int64_t of[3] = {a[i], b ? b[i] : 0, c ? c[i] : 0};
            Value arg[3], y;
            bool ok = kinds[0] <= 2 && kinds[1] <= 2 && kinds[2] <= 2;
            for (int j = 0; j < 3; j++) arg[j] = kinds[j] ? number_at(kinds[j], of[j]) : v_null();
            ok = ok && n->w->fdef->fn(r->ctx, n->w, n->w->nargs, arg, &y) && (y.type == VT_NULL || y.type == VT_INT || y.type == VT_REAL);
            to[i] = 0;
            out[i] = 0;
            if (!ok) r->odd[i] = 1, r->any_odd = true;
            else if (y.type == VT_INT) to[i] = 1, out[i] = y.u.i;
            else if (y.type == VT_REAL) put_real(y.u.r, &to[i], &out[i]);
        }
        r->ctx->err = was;
        return true;
    }
    case EN_AND:
    case EN_OR:
        for (size_t i = 0; i < r->n; i++) {
            const int x = truth(r, i, ka[i], a[i]), y = truth(r, i, kb[i], b[i]), ends = n->kind == EN_OR; /* (a value that settles it) */
            to[i] = x == ends || y == ends || (x >= 0 && y >= 0);
            out[i] = to[i] && (x == ends || y == ends ? ends : !ends);
        }
        return true;
    case EN_NOT:
        for (size_t i = 0; i < r->n; i++) {
            const int x = truth(r, i, ka[i], a[i]);
            to[i] = x >= 0;
            out[i] = x == 0;
        }
        return true;
    case EN_CHOOSE:
        for (size_t i = 0; i < r->n; i++) {
            const bool x = truth(r, i, ka[i], a[i]) == 1;
            to[i] = x ? kb[i] : kc[i];
            out[i] = x ? b[i] : c[i];
        }
        return true;
    case EN_COND:
        if (!decide(r, n, yes, no)) return false;
        for (size_t i = 0; i < r->n; i++) to[i] = yes[i] | no[i];
        for (size_t i = 0; i < r->n; i++) out[i] = yes[i];
        return true;
    case EN_IF:
        if (!decide(r, n, yes, no)) return false;
        for (size_t i = 0; i < r->n; i++) to[i] = yes[i] ? ka[i] : kb[i];
        for (size_t i = 0; i < r->n; i++) out[i] = yes[i] ? a[i] : b[i];
        return true;
    case EN_ELSE:
        for (size_t i = 0; i < r->n; i++) to[i] = ka[i] ? ka[i] : kb[i];
        for (size_t i = 0; i < r->n; i++) out[i] = ka[i] ? a[i] : b[i];
        return true;
    default:
        operation(r, n->kind, ka, a, kb, b, to, out);
        return true;
    }
}

/* The rows the loops left, one by one. */
static bool odd_rows(Run *r, const ColExpr *x, uint8_t *k, int64_t *v) {
    EvalCtx *ctx = r->ctx;
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    bool ok = true;
    for (size_t i = 0; i < r->n && ok; i++) {
        if (!r->odd[i]) continue;
        const Row *row = r->t->rows.items[r->at ? r->at[i] : r->lo + i];
        ctx->row = row->vals;
        ctx->rowid = row->rowid;
        Value y;
        ok = eval_expr(ctx, x->e, &y) && (y.type == VT_NULL || y.type == VT_INT || y.type == VT_REAL);
        if (!ok) break;
        k[i] = y.type == VT_NULL ? 0 : y.type == VT_INT ? 1 : 2;
        if (y.type == VT_INT) v[i] = y.u.i;
        else if (y.type == VT_REAL) memcpy(&v[i], &y.u.r, sizeof v[i]);
    }
    *ctx = was;
    return ok;
}

/* The conditions' columns, brought up to date by colcache_views. */
static bool caches(Table *t, const ExprNode *n) {
    if (!n) return true;
    for (int i = 0; n->cond && i < n->cond->ncols; i++) {
        ((ExprNode *)n)->cs[i] = cc_get(t, n->cond->cols[i]);
        if (!n->cs[i]) return false;
    }
    return caches(t, n->a) && caches(t, n->b) && caches(t, n->c);
}

/* Is there a condition on columns in n (coltree.h, for rows that lie side by side)? */
static bool conditions(const ExprNode *n) { return n && (n->cond || conditions(n->a) || conditions(n->b) || conditions(n->c)); }

/* The values of the m rows ix alone, a block of them at a time. */
static bool view_of_some(Run *r, const ColExpr *x, const uint32_t *ix, size_t m, uint8_t *k, int64_t *v) {
    uint8_t *kinds = arena_alloc_raw(r->ctx->arena, CC_B);
    int64_t *values = arena_alloc_raw(r->ctx->arena, sizeof *values * CC_B);
    for (size_t lo = 0; lo < m; lo += CC_B) {
        r->at = ix + lo;
        r->n = m - lo < CC_B ? m - lo : CC_B;
        if (r->any_odd) memset(r->odd, 0, sizeof r->odd);
        r->any_odd = false;
        const uint8_t *bk;
        const int64_t *bv;
        if (!block(r, x->root, &bk, &bv)) return false;
        memcpy(kinds, bk, r->n);
        memcpy(values, bv, sizeof *values * r->n);
        if (r->any_odd && !odd_rows(r, x, kinds, values)) return false;
        for (size_t i = 0; i < r->n; i++) {
            if (kinds[i] > 2) return false;
            k[r->at[i]] = kinds[i];
            v[r->at[i]] = values[i];
        }
    }
    return true;
}

bool colexpr_view_with(EvalCtx *ctx, const ColExpr *x, Table *t, const uint32_t *ix, size_t m, uint8_t *kinds, int64_t *distances, ColView *out) {
    for (int i = 0; i < x->ndist; i++) {
        ExprNode *n = x->dist[i];
        if (n->q.type != VT_VECTOR) continue;
        n->k = kinds;
        n->v = distances;
        n->whole = n->given = true;
    }
    const bool ok = colexpr_view(ctx, x, t, ix, m, out);
    for (int i = 0; i < x->ndist; i++) x->dist[i]->given = false;
    return ok;
}

bool colexpr_view(EvalCtx *ctx, const ColExpr *x, Table *t, const uint32_t *ix, size_t m, ColView *out) {
    ColView cols[COLS_MOST];
    if (!colcache_views(t, x->cols, x->ncols, cols) || !caches(t, x->root)) return false;
    const size_t n = t->rows.len;
    for (int i = 0; i < x->ndist; i++) {
        if (x->dist[i]->q.type == VT_VECTOR && !x->dist[i]->given) distances_of_all(ctx, t, x->dist[i], ix, m);
    }
    uint8_t *k = arena_alloc_raw(ctx->arena, n + 1);
    int64_t *v = arena_alloc_raw(ctx->arena, sizeof *v * (n + 1));
    Run *r = arena_alloc(ctx->arena, sizeof *r);
    *r = (Run){.ctx = ctx, .t = t, .cols = cols};
    if (ix && m * 3 < n && x->text == -1 && !conditions(x->root)) {
        memset(k, 0, n);
        *out = (ColView){k, v, n};
        return view_of_some(r, x, ix, m, k, v);
    }
    bool *some = ix ? arena_alloc(ctx->arena, cc_nblocks(n) + 1) : NULL; /* the blocks with rows of ix */
    for (size_t i = 0; i < m && ix; i++) some[ix[i] / CC_B] = true;
    for (size_t lo = 0; lo < n; lo += CC_B) {
        if (some && !some[lo / CC_B]) {
            memset(k + lo, 0, n - lo < CC_B ? n - lo : CC_B);
            continue;
        }
        r->lo = lo;
        r->n = n - lo < CC_B ? n - lo : CC_B;
        if (r->any_odd) memset(r->odd, 0, sizeof r->odd);
        r->any_odd = false;
        const uint8_t *bk;
        const int64_t *bv;
        if (!block(r, x->root, &bk, &bv)) return false;
        memcpy(k + lo, bk, r->n);
        memcpy(v + lo, bv, sizeof *v * r->n);
        if (r->any_odd && !odd_rows(r, x, k + lo, v + lo)) return false;
        if (x->text != -1) continue;
        for (size_t i = lo; i < lo + r->n; i++) {
            if (k[i] > 2) return false;
        }
    }
    *out = (ColView){k, v, n};
    return true;
}

/* ---- as a condition ---- */

struct ColCond {
    const ColExpr *x;
    uint64_t version; /* the table's, when the columns were read */
    ColView cols[COLS_MOST];
    Run r;
};

ColCond *colexpr_cond(EvalCtx *ctx, const ColExpr *x, Table *t) {
    ColCond *c = arena_alloc(ctx->arena, sizeof *c);
    if (!colcache_views(t, x->cols, x->ncols, c->cols) || !caches(t, x->root)) return NULL;
    c->x = x;
    c->version = t->version;
    c->r = (Run){.ctx = ctx, .t = t, .cols = c->cols};
    return c;
}

size_t colexpr_pass(ColCond *c, uint32_t *pos, size_t m) {
    Run *r = &c->r;
    if (!m) return 0;
    if (r->t->version != c->version) return SIZE_MAX;
    r->lo = (pos[0] & ~CC_UNDECIDED) / CC_B * CC_B;
    r->n = r->t->rows.len - r->lo < CC_B ? r->t->rows.len - r->lo : CC_B;
    if (r->any_odd) memset(r->odd, 0, sizeof r->odd);
    r->any_odd = false;
    const uint8_t *k;
    const int64_t *v;
    if (!block(r, c->x->root, &k, &v)) return SIZE_MAX;
    size_t o = 0;
    for (size_t j = 0; j < m; j++) {
        const size_t i = (pos[j] & ~CC_UNDECIDED) - r->lo;
        if (r->odd[i] || k[i] > 2) pos[o++] = pos[j] | CC_UNDECIDED;
        else if (k[i] == 1 ? v[i] != 0 : k[i] == 2 && real_at(2, v[i]) != 0) pos[o++] = pos[j];
    }
    return o;
}
