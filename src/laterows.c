#include "laterows.h"
#include "astwalk.h"
#include "cold.h"
#include "groupbest.h"
#include "rowhold.h"

static bool nothing(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static void unfill(const Select *s, const SourceList *sl, EvalCtx *ctx) {
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    cold_unfill(&sc);
}

/* Is a query of its own among the results that no order needs? */
static bool asks_late(const Select *s, const ReadySelect *r) {
    bool late = false;
    for (int i = 0; i < r->ncols; i++) late = late || expr_has_subquery(r->rcs[i].e);
    for (int i = 0; i < s->norder && late; i++) late = !expr_has_subquery(r->ref[i] >= 0 ? r->rcs[r->ref[i]].e : s->order[i].e);
    return late;
}

/* ---- of one table ---- */

static bool of_one(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done) {
    const SourceList *sl = r->sl;
    Arena *a = ctx->arena;
    if (!asks_late(s, r)) return true;
    Select *q = best_copy(a, s, s->where);
    ResultCol *rc = arena_alloc(a, sizeof *rc);
    Expr *id = arena_alloc(a, sizeof *id);
    *id = (Expr){.kind = EX_COLUMN, .name = "rowid", .col = -1, .aff = AFF_INTEGER, .bound = true};
    *rc = (ResultCol){id, NULL, "id"};
    int *ref = arena_alloc(a, sizeof *ref * (size_t)s->norder);
    q->cols = rc;
    q->ncols = 1;
    q->order = arena_alloc(a, sizeof *q->order * (size_t)s->norder);
    for (int i = 0; i < s->norder; i++) {
        q->order[i] = s->order[i];
        if (r->ref[i] >= 0) q->order[i].e = r->rcs[r->ref[i]].e;
        ref[i] = -1;
    }
    ReadySelect first = {.of = q, .sl = sl, .rcs = rc, .ncols = 1, .ref = ref};
    EvalCtx own = *ctx;
    own.sel = q;
    RowSink none = {.err = ctx->err};
    RowHold h;
    row_hold(&h, &none, a, 1);
    h.sink.begin = nothing;
    bool ok = ready_rows(q, &first, &own, limit + offset, 0, &h.sink);
    unfill(s, sl, ctx);
    if (ok) { /* (WHERE is true for all of them) */
        cold_allow((Db *)ctx->db, sl->src[0].t, h.rows.len);
        Select *of = best_copy(a, s, best_key_in(a, id, &h, h.rows.len));
        ReadySelect rows = *r;
        rows.of = of;
        own.sel = of;
        *done = true;
        ok = ready_rows(of, &rows, &own, limit, offset, sink);
    }
    row_hold_free(&h);
    return ok;
}

/* ---- of a join ---- */

/* The rowids of the first rows of source k by its column e, those that its own
 * conditions let through, and *n: how many of them no other one is equal to or
 * before; *all: there are no more. */
static bool first_ids(Select *s, const SourceList *sl, EvalCtx *ctx, int k, const Expr *e, const OrderTerm *by, int64_t take, RowHold *h, size_t *n, bool *all) {
    Arena *a = ctx->arena;
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    if (access_reorders(&sc)) access_drop_fills(&sc, s->where);
    access_terms(&sc, s->where);
    Source *one = arena_alloc(a, sizeof *one);
    *one = sl->src[k];
    one->base = 0;
    SourceList list = {.src = one, .n = 1, .width = one->t->ncols + 1};
    Select *q = arena_alloc(a, sizeof *q);
    ResultCol *rcs = arena_alloc(a, sizeof *rcs * 2);
    Expr *id = arena_alloc(a, sizeof *id);
    int *ref = arena_alloc(a, sizeof *ref);
    *id = (Expr){.kind = EX_COLUMN, .name = "rowid", .col = -1, .aff = AFF_INTEGER, .bound = true};
    rcs[0] = (ResultCol){id, NULL, "id"};
    rcs[1] = (ResultCol){access_rebased(a, e, &sl->src[k]), NULL, "by"};
    ref[0] = 1;
    *q = (Select){.from = &s->from[k], .nfrom = 1, .where = (Expr *)access_own_plain(&sc, k), .cols = rcs, .ncols = 2, .order = arena_alloc(a, sizeof *q->order), .norder = 1};
    q->order[0] = (OrderTerm){.e = rcs[1].e, .desc = by->desc};
    ReadySelect r = {.of = q, .sl = &list, .rcs = rcs, .ncols = 2, .ref = ref};
    EvalCtx own = *ctx;
    own.sel = q;
    own.scope = &list;
    RowSink none = {.err = ctx->err};
    row_hold(h, &none, a, 2);
    h->sink.begin = nothing;
    const bool ok = ready_rows(q, &r, &own, take + 1, 0, &h->sink);
    *n = h->rows.len;
    *all = ok && (int64_t)*n <= take;
    if (ok && !*all) {
        const Value last = h->rows.items[*n - 1][1];
        while (*n && value_compare(h->rows.items[*n - 1][1], last) == 0) --*n;
    }
    return ok;
}

/* Is each group of one row of source k? (Then the first rows' groups are the first ones, and whole.) */
static bool by_row(const Select *s, const SourceList *sl, int k) {
    const Table *t = sl->src[k].t;
    for (int i = 0; i < s->ngroup; i++) {
        const int c = access_level_col(sl, k, s->group[i]);
        if (c >= 0 && (c == t->ncols || c == t->ipk)) return true;
    }
    return false;
}

static bool of_join(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done) {
    enum { ROUNDS = 2, MORE = 8, MEMORY = ROWS_FROM(50000) /* rows: fewer lead without a query of their own (lead.c) */ };
    const SourceList *sl = r->sl;
    Arena *a = ctx->arena;
    int col = -1;
    const Expr *e = lead_term(s, r->rcs, r->ref);
    const int64_t most = limit + offset;
    const int k = e ? lead_source(s, sl, e, ctx, most, &col) : -1;
    if (k < 0 || expr_collation(e) || (r->grouped && !by_row(s, sl, k))) return true;
    const Table *to = sl->src[k].t, *t = to->origin ? to->origin : to;
    const uint64_t many = to->origin ? t->root_rows : t->rows.len;
    if ((!to->origin && (!r->grouped || many < MEMORY)) || t->norowid || t->auto_index || to->fts || to->matched || t->part || col < 0 || col >= t->ncols || col == t->ipk) return true;
    for (size_t i = 0; i < t->keys.len + t->indexes.len; i++) { /* (an index has the order: lead.c) */
        const TableKey *x = i < t->keys.len ? &t->keys.items[i] : &t->indexes.items[i - t->keys.len];
        if (x->cols[0] == col) return true;
    }
    bool ok = true;
    int64_t take = lead_rows_needed(s, sl, ctx, k, most);
    for (int round = 0; ok && !*done && take && round < ROUNDS && (uint64_t)take <= many / 16; round++, take *= MORE) {
        RowHold h, rows;
        size_t n;
        bool all;
        ok = first_ids(s, sl, ctx, k, e, &s->order[0], take, &h, &n, &all);
        unfill(s, sl, ctx);
        if (sl->src[k].t != to) { /* (it was read whole after all) */
            row_hold_free(&h);
            return ok;
        }
        if (ok && (n || all)) {
            if (to->origin) cold_allow((Db *)ctx->db, to, n);
            Expr *id = arena_alloc(a, sizeof *id);
            *id = (Expr){.kind = EX_COLUMN, .name = "rowid", .col = sl->src[k].base + to->ncols, .aff = AFF_INTEGER, .bound = true, .off = e->off, .end = e->end};
            Select *of = best_copy(a, s, best_also(a, best_key_in(a, id, &h, n), s->where));
            ReadySelect all_of = *r;
            EvalCtx own = *ctx;
            all_of.of = of;
            own.sel = of;
            row_hold(&rows, sink, a, r->ncols);
            ok = ready_rows(of, &all_of, &own, limit, offset, &rows.sink);
            *done = !ok || all || (int64_t)rows.rows.len == limit;
            if (ok && *done) ok = row_hold_give(&rows);
            else row_hold_free(&rows);
            if (!*done) unfill(s, sl, ctx);
        }
        row_hold_free(&h);
    }
    return ok;
}

bool late_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done) {
    enum { MOST = 1000 };
    const Db *db = ctx->db;
    const SourceList *sl = r->sl;
    *done = false;
    bool cold = false;
    for (int i = 0; i < sl->n; i++) cold = cold || sl->src[i].t->origin;
    if ((!cold && !r->grouped) || ctx->parent || s->correlated || db->dry || db->plan || limit < 1 || limit > MOST || offset > MOST || !s->norder || !r->ref || s->distinct || r->wins.len ||
        r->embeds || s->best_only || s->outer_aggs) return true;
    if (sl->n > 1) return of_join(s, r, ctx, limit, offset, sink, done);
    if (!sl->n) return true;
    const Table *t = sl->src[0].t;
    return r->grouped || t->origin->norowid || t->fts || t->matched || t->origin->part || of_one(s, r, ctx, limit, offset, sink, done);
}
