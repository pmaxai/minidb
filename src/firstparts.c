#include "firstparts.h"
#include "cold.h"
#include "groupbest.h"
#include "groupcap.h"
#include "rowhold.h"

enum { LARGE = ROWS_FROM(4096), MOST = 1000 };

static bool nothing(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

/* Does every window function have e among its PARTITION BY terms? */
static bool parts_all(const ExprList *wins, const Expr *e) {
    for (size_t i = 0; i < wins->len; i++) {
        const WindowSpec *w = wins->items[i]->win;
        int j = 0;
        while (j < w->npart && !expr_same(w->part[j], e)) j++;
        if (j == w->npart) return false;
    }
    return wins->len > 0;
}

/* The first and the n-th value of o's term, which is of a column, among all
 * that the rows have. False: there are fewer (or, with *ok false, an error). */
static bool nth_value(Select *s, const SourceList *sl, EvalCtx *outside, const OrderTerm *o, int64_t n, Value v[2], bool *ok) {
    Arena *a = outside->arena;
    Select *q = arena_alloc(a, sizeof *q);
    ResultCol *rc = arena_alloc(a, sizeof *rc);
    int *ref = arena_alloc(a, sizeof *ref);
    *rc = (ResultCol){o->e, NULL, "key"};
    *q = (Select){.from = s->from, .nfrom = s->nfrom, .where = s->where, .cols = rc, .ncols = 1, .subs = s->subs, .order = arena_alloc(a, sizeof *q->order), .norder = 1, .group = arena_alloc(a, sizeof *q->group), .ngroup = 1};
    q->order[0] = *o;
    q->group[0] = o->e;
    ReadySelect r = {.of = q, .sl = sl, .rcs = rc, .ncols = 1, .ref = ref, .grouped = true};
    EvalCtx ctx = *outside;
    ctx.sel = q;
    RowSink none = {.err = outside->err};
    RowHold h;
    row_hold(&h, &none, a, 1);
    h.sink.begin = nothing;
    *ok = ready_rows(q, &r, &ctx, n, 0, &h.sink);
    Scan sc;
    scan_init(&sc, sl, s->from, &ctx);
    cold_unfill(&sc);
    const bool there = *ok && (int64_t)h.rows.len == n;
    if (there) v[0] = h.rows.items[0][0], v[1] = h.rows.items[n - 1][0];
    row_hold_free(&h);
    return there;
}

static Expr *test(Arena *a, OpKind op, Expr *x, Value v) {
    Expr *e = arena_alloc(a, sizeof *e), *lit = arena_alloc(a, sizeof *lit);
    *lit = (Expr){.kind = EX_LITERAL, .lit = v, .konst = true, .bound = true, .off = x->off, .end = x->end};
    *e = (Expr){.kind = EX_BINARY, .op = op, .a = x, .b = lit, .bound = true, .off = x->off, .end = x->end};
    return e;
}

const Expr *first_partitions(Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, EvalCtx *ctx, const ExprList *wins, int64_t limit, int64_t offset) {
    const Db *db = ctx->db;
    Arena *a = ctx->arena;
    OrderTerm o;
    int64_t most;
    const bool lead = s->rn_lead && s->lead && s->lead->e;
    if (ctx->parent || s->correlated || db->dry || db->plan) return s->where;
    if (lead) {
        const int kind = s->rn ? (int)window_kind(s->rn) : -1;
        if (kind != WK_ROW_NUMBER && kind != WK_RANK && kind != WK_DENSE_RANK) return s->where; /* (sum(x) <= 3 may leave none of a partition) */
        o = *s->lead;
        most = s->rn_lead;
    } else {
        if (limit < 1 || limit > MOST || offset > MOST || !s->norder || !ref || s->distinct || s->rn_most) return s->where;
        o = s->order[0];
        if (ref[0] >= 0) o.e = rcs[ref[0]].e;
        most = limit + offset;
    }
    if (o.e->kind != EX_COLUMN || o.e->depth || o.e->col < 0 || expr_collation(o.e) || most > 2 * MOST || !parts_all(wins, o.e)) return s->where;
    bool large = false, ok;
    for (int i = 0; i < sl->n; i++) {
        const Table *t = sl->src[i].t;
        if (t->gen || t->stream || sl->src[i].lateral) return s->where;
        large = large || (t->origin ? t->origin->root_rows : table_rows(t)) >= LARGE;
    }
    Value end[2];
    if (!large || few_groups_there(s, sl, ctx, o.e, most - 1)) return s->where; /* (all of them are among the first) */
    if (!nth_value(s, sl, ctx, &o, most, end, &ok)) return s->where; /* (an error comes again) */
    const Value last = end[1];
    const bool nulls = end[0].type == VT_NULL; /* (they come first) */
    if (last.type == VT_NULL && !nulls) return s->where;
    Expr *null = test(a, OP_IS, o.e, v_null()), *cut = null;
    if (last.type != VT_NULL) {
        cut = test(a, o.desc ? OP_GE : OP_LE, o.e, last);
        if (nulls) {
            Expr *or = arena_alloc(a, sizeof *or);
            *or = (Expr){.kind = EX_BINARY, .op = OP_OR, .a = cut, .b = null, .bound = true, .off = cut->off, .end = cut->end};
            cut = or;
        }
    }
    if (lead) *s->rn_cut = true;
    return best_also(a, s->where, cut);
}
