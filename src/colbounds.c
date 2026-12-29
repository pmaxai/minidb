#include "colbounds.h"

#include "colexpr.h"
#include "vcache.h"
#include "vecscan.h"

#include <math.h>
#include <string.h>

static void down(double *h, size_t n, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, m = i;
        if (l < n && h[l] > h[m]) m = l;
        if (l + 1 < n && h[l + 1] > h[m]) m = l + 1;
        if (m == i) return;
        const double x = h[i];
        h[i] = h[m];
        h[m] = x;
        i = m;
    }
}

/* The values that the bounds give for the rows pos: bound by position. */
static bool values_at(EvalCtx *ctx, const ColExpr *x, Table *t, const uint32_t *pos, size_t m, const float *bound, uint8_t *kinds, ColView *out) {
    int64_t *v = arena_alloc_raw(ctx->arena, sizeof *v * (t->rows.len + 1));
    for (size_t i = 0; i < m; i++) {
        const double d = bound[i];
        memcpy(&v[pos[i]], &d, sizeof d);
    }
    return colexpr_view_with(ctx, x, t, pos, m, kinds, v, out);
}

bool scan_by_bounds(Scan *sc, const Expr *e, const OrderTerm *by, const uint32_t *ix, size_t from, size_t m, size_t k) {
    enum { LEAST = ROWS_FROM(4096), WORTH = 4 /* rows for each that is left */ };
    EvalCtx *ctx = sc->ctx;
    Arena *a = ctx->arena;
    Table *t = sc->sl->src[0].t;
    int col;
    bool l2, strict;
    Value q;
    const ColExpr *x = m >= LEAST && k < m / 8 && vector_scan_codes() ? colexpr_of(ctx, e, t, m) : NULL;
    if (!x || !colexpr_linear(x, &col, &l2, &q, &strict)) return false;
    VCache *vc = vec_copy_pays(t, col, m) ? vcache_get(t, col, l2) : vcache_peek(t, col, l2);
    if (!vc) return false;
    uint32_t *pos = arena_alloc_raw(a, sizeof *pos * (m + 1));
    for (size_t i = 0; i < m; i++) pos[i] = ix ? ix[i] : (uint32_t)(from + i);
    const bool first_null = by->nulls ? by->nulls == 1 : !by->desc;
    if (vcache_none(vc)) {
        const size_t with = vcache_split(vc, pos, m, arena_alloc_raw(a, sizeof *pos * (m + 1)));
        if (with < m && (!strict || first_null)) return false;
        m = with;
    }
    float *lb = arena_alloc_raw(a, sizeof *lb * (m + 1)), *ub = arena_alloc_raw(a, sizeof *ub * (m + 1));
    if (k >= m || !vcache_bounds(vc, q.u.v, q.n, pos, m, lb, ub)) return false;
    uint8_t *kinds = arena_alloc(a, t->rows.len + 1);
    for (size_t i = 0; i < m; i++) kinds[pos[i]] = 2;
    ColView one, two;
    if (!values_at(ctx, x, t, pos, m, lb, kinds, &one) || !values_at(ctx, x, t, pos, m, ub, kinds, &two)) return false;
    /* the k-th smallest of what the values are at the most (the largest first: of their opposites) */
    double *least = arena_alloc_raw(a, sizeof *least * (m + 1)), *h = arena_alloc_raw(a, sizeof *h * (k + 1));
    size_t have = 0, n = 0;
    for (size_t i = 0; i < m; i++) {
        const uint32_t p = pos[i];
        if (!one.kind[p] && !two.kind[p] && !first_null) continue; /* (NULL: after all others) */
        if (one.kind[p] != 2 || two.kind[p] != 2) return false;
        double u, v;
        memcpy(&u, &one.iv[p], sizeof u);
        memcpy(&v, &two.iv[p], sizeof v);
        if (by->desc) u = -u, v = -v;
        const double most = u > v ? u : v;
        pos[n] = p;
        least[n++] = u > v ? v : u;
        if (have < k) {
            h[have++] = most;
            for (size_t j = have == k ? k / 2 : 0; j-- > 0;) down(h, k, j);
        } else if (most < h[0]) {
            h[0] = most;
            down(h, k, 0);
        }
    }
    if (have < k || !isfinite(h[0])) return false;
    const double last = h[0] + 1e-9 * (fabs(h[0]) + 1); /* (rounding) */
    size_t left = 0;
    for (size_t i = 0; i < n; i++) {
        pos[left] = pos[i];
        left += least[i] <= last;
    }
    if (left > m / WORTH) return false;
    sc->ix = pos;
    sc->ix_n = left;
    sc->next = 0;
    sc->narrowed = true;
    return true;
}
