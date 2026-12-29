/* WHERE vec_distance_cosine(v, q) < 0.4 on a table whose rows are still in
 * the file: the index stored there (vec_cold.c) finds the rows within the
 * distance; the conditions are tested on them as ever. Not if they are more
 * than a 32nd of the table: then reading it all takes less. */
#include "cold.h"
#include "cold_int.h"
#include "exec_int.h"
#include "vecscan.h"

bool cold_near(EvalCtx *outside, const Source *src, const FromItem *item, const Expr *where, int64_t want) {
    Table *to = src->t, *t = to->origin;
    Source one = *src;
    one.base = 0;
    one.join_base = 0;
    SourceList list = {.src = &one, .n = 1, .width = to->ncols + 1};
    EvalCtx ctx = *outside;
    ctx.scope = &list;
    double below;
    const Expr *e = cap_term(&ctx, &one, where, &below);
    if (!e || t->root_rows < ROWS_FROM(4096) || !cold_charge(t, 0)) return false;
    Scan sc;
    scan_init(&sc, &list, item, &ctx);
    sc.topk_e = e;
    sc.topk_k = (int64_t)(t->root_rows / 32);
    sc.topk_last = sc.topk_exact = sc.topk_within = true;
    sc.topk_below = below;
    sc.topk_first = want;
    const bool ok = vindex_cold_topk(&sc, t, to, NULL);
    /* (one after the other in pages that are there: about three rows of a pass; if it gave up, one may follow) */
    const uint64_t took = sc.rows_read * 3, most = t->root_rows / 3;
    cold_charge(t, ok || took < most ? took : most);
    if (ok) to->cold_work = 1; /* filled */
    return ok;
}
