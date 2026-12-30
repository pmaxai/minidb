/* Groups that will not be in the result, left out before the rest are
 * sorted by their keys (select_int.h groups_cut): those that HAVING drops,
 * and with ORDER BY … LIMIT k those behind the k best by its first term.
 * With hundreds of thousands of groups the sort, and reading them in its
 * order, is most of the work. */
#include <stdlib.h>
#include <string.h>

#include "astwalk.h"
#include "select_int.h"

enum { MANY_GROUPS = ROWS_FROM(2048), MOST_BEST = 1000 };

/* a before b by the ORDER BY term? */
static inline int by_term(const OrderTerm *by, const Value *a, const Value *b) {
    const int c = value_compare(*a, *b);
    return by->desc ? -c : c;
}

/* The k best values so far as a heap, the worst of them on top. */
static void sift(const OrderTerm *by, const Value **h, size_t n, size_t i) {
    for (;;) {
        size_t worst = i;
        for (size_t c = 2 * i + 1; c <= 2 * i + 2 && c < n; c++) {
            if (by_term(by, h[c], h[worst]) > 0) worst = c;
        }
        if (worst == i) return;
        const Value *x = h[i];
        h[i] = h[worst];
        h[worst] = x;
        i = worst;
    }
}

/* Aggregates whose results are cheap to have twice. */
static bool cheap(const GroupScan *g) {
    for (int i = 0; i < g->nagg; i++) {
        if (g->kinds[i] == AGG_GROUP_CONCAT || g->kinds[i] == AGG_JSON_ARRAY || g->kinds[i] == AGG_JSON_OBJECT || g->kinds[i] == AGG_PERCENTILE) return false;
    }
    return true;
}

bool groups_cut(GroupScan *g, Expr *on_keys, Expr *on_all, const Expr *e, const OrderTerm *by, int64_t most) {
    const size_t n = g->groups.len;
    if (e && (most < 1 || most > MOST_BEST || (size_t)most * 4 > n || by->nulls || expr_collation(e) || expr_collation(by->e) || expr_has_subquery(e) || !cheap(g))) e = NULL;
    if (n < MANY_GROUPS || (!on_keys && !on_all && !e)) return false;
    EvalCtx *ctx = g->sc->ctx;
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    Value *aggs = arena_alloc(ctx->arena, sizeof(Value) * (size_t)(g->nagg + 1));
    uint32_t *kept = xmalloc(sizeof *kept * n);
    Value *term = e ? xmalloc(sizeof *term * n) : NULL;
    const Value **best = e ? xmalloc(sizeof *best * (size_t)most) : NULL;
    const size_t k = (size_t)most;
    size_t m = 0, nb = 0;
    bool ok = true;
    for (size_t i = 0; i < n && ok; i++) {
        Group *gr = &g->groups.items[i];
        if (i + 16 < n) __builtin_prefetch(g->groups.items[i + 16].row);
        bool keep = true;
        ctx->row = gr->row;
        ctx->rowid = gr->rowid;
        ctx->agg_vals = NULL;
        ok = where_ok(ctx, on_keys, &keep);
        for (int a = 0; a < g->nagg && ok && keep; a++) ok = agg_final(&gr->states[a], g->kinds[a], g->calls[a], ctx, &aggs[a]);
        ctx->agg_vals = aggs;
        if (ok && keep) ok = where_ok(ctx, on_all, &keep);
        if (!ok || !keep) continue;
        if (e) {
            if (!(ok = eval_expr(ctx, e, &term[m]))) break;
            if (nb < k) {
                best[nb++] = &term[m];
                for (size_t j = nb == k ? k / 2 : 0; j-- > 0;) sift(by, best, k, j);
            } else {
                const int c = by_term(by, &term[m], best[0]);
                if (c > 0) continue;
                if (c < 0) {
                    best[0] = &term[m];
                    sift(by, best, k, 0);
                }
            }
        }
        kept[m++] = (uint32_t)i;
        if (e && i == MANY_GROUPS && m > MANY_GROUPS / 4 * 3) { /* (most have the same value: no use) */
            e = NULL;
            ok = on_keys || on_all;
        }
    }
    *ctx = was;
    size_t out = 0;
    for (size_t i = 0; i < m && ok; i++) { /* (without a look at the others' aggregates: only DISTINCT ones hold memory) */
        if (e && nb == k && by_term(by, &term[i], best[0]) > 0) continue;
        kept[out++] = kept[i];
    }
    if (ok) {
        for (size_t i = 0, next = 0; i < n; i++) {
            if (next < out && kept[next] == i) {
                g->groups.items[next++] = g->groups.items[i];
                continue;
            }
            for (int a = 0; a < g->nagg && !g->borrowed; a++) {
                if (g->calls[a]->distinct) agg_free(&g->groups.items[i].states[a]);
            }
        }
        g->groups.len = out;
    }
    free(best);
    free(term);
    free(kept);
    return ok; /* (an error: whoever reads the groups in their order reports it) */
}
