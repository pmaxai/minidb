#include "subbest.h"
#include "aggregate.h"
#include "cold.h"
#include "groupbest.h"
#include "rowhold.h"

#include <string.h>

enum { MOST = 1000, MOST_COLD = 100 }; /* (that many of a table in the file are found without reading all of it) */

typedef struct ByBest {
    Select *s;
    ReadySelect *r;
    EvalCtx *ctx;
    int64_t limit, offset;
    Select *sub;
    SubKey k;
    Expr *key; /* k.out, as s has it */
    bool first; /* rows whose best is NULL come first */
    bool cold;  /* the subquery's table is in the file */
    bool whole; /* … where one of the subquery's rows has no distance (ORDER BY distance LIMIT 1, not min()) */
} ByBest;

static Expr *number(Arena *a, int64_t n) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_LITERAL, .lit = v_int(n), .konst = true, .bound = true};
    return e;
}

static bool nothing(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static void anew(const ByBest *b, EvalCtx *ctx) {
    Scan sc;
    scan_init(&sc, b->r->sl, b->s->from, ctx);
    cold_unfill(&sc);
}

/* The keys of the rows of s for which the subquery finds none, up to MOST + 1. */
static bool without(const ByBest *b, RowHold *h) {
    Arena *a = b->ctx->arena;
    Select *x = best_copy(a, b->sub, b->sub->where);
    x->cols = arena_alloc(a, sizeof *x->cols);
    x->cols[0] = (ResultCol){number(a, 1), NULL, "1"};
    x->res0 = NULL;
    x->res = NULL;
    x->nres = 0;
    x->per_key = NULL;
    x->lookup = NULL;
    x->ranges = NULL;
    x->xstate = 0;
    x->ncache = 0;
    x->cached = false;
    Expr *some = arena_alloc(a, sizeof *some), *none = arena_alloc(a, sizeof *none);
    *some = (Expr){.kind = EX_EXISTS, .sub = x, .bound = true};
    *none = (Expr){.kind = EX_UNARY, .op = OP_NOT, .a = some, .bound = true};
    Select *q = best_copy(a, b->s, best_also(a, b->s->where, none));
    ResultCol *rcs = arena_alloc(a, sizeof *rcs);
    rcs[0] = (ResultCol){b->key, NULL, "key"};
    q->norder = 0;
    ReadySelect r = *b->r;
    r.of = q;
    r.rcs = rcs;
    r.ncols = 1;
    r.ref = NULL;
    r.pins = r.embeds = false;
    EvalCtx ctx = *b->ctx;
    ctx.sel = q;
    const bool ok = ready_rows(q, &r, &ctx, MOST + 1, 0, &h->sink);
    anew(b, &ctx);
    return ok;
}

/* The keys and values of the first so many groups of the subquery's rows. */
static bool groups(const ByBest *b, int64_t most, RowHold *h) {
    Arena *a = b->ctx->arena;
    Db *db = b->ctx->db;
    Select *q = sub_without_key(b->ctx, b->sub, &b->k);
    q->cols = arena_alloc(a, sizeof *q->cols * 2);
    q->cols[0] = (ResultCol){(Expr *)b->k.in, NULL, "key"};
    q->cols[1] = b->sub->cols[0];
    q->ncols = 2;
    q->group = arena_alloc(a, sizeof *q->group);
    q->group[0] = (Expr *)b->k.in;
    q->ngroup = 1;
    q->order = arena_alloc(a, sizeof *q->order);
    q->order[0] = b->s->order[0];
    q->order[0].e = number(a, 2);
    q->order[0].e->konst = q->order[0].e->bound = false;
    q->norder = 1;
    q->limit = number(a, most);
    h->sink.begin = nothing;
    const uint64_t colds = db->cold_uses;
    const bool ok = run_select(db, q, &h->sink, b->ctx->err, NULL); /* (the key alone was of the row outside) */
    cold_release(db, colds);
    return ok;
}

/* Has none of the subquery's rows, whatever their key, a distance that is NULL? */
static bool all_known(const ByBest *b, RowSink *sink, bool *known) {
    Arena *a = b->ctx->arena;
    Db *db = b->ctx->db;
    Select *q = sub_without_key(b->ctx, b->sub, &b->k);
    q->cols = arena_alloc(a, sizeof *q->cols);
    q->cols[0] = (ResultCol){b->sub->cols[0].e->args[0], NULL, "best"};
    q->ncols = 1;
    q->order = arena_alloc(a, sizeof *q->order);
    q->order[0] = (OrderTerm){.e = number(a, 1), .desc = b->s->order[0].desc, .nulls = 1};
    q->order[0].e->konst = q->order[0].e->bound = false;
    q->norder = 1;
    q->limit = number(a, 1);
    RowHold h;
    row_hold(&h, sink, a, 1);
    h.sink.begin = nothing;
    const uint64_t colds = db->cold_uses;
    const bool ok = run_select(db, q, &h.sink, b->ctx->err, b->ctx);
    *known = ok && h.rows.len && h.rows.items[0][0].type != VT_NULL;
    cold_release(db, colds);
    row_hold_free(&h);
    return ok;
}

/* The rows of s with one of the keys, *got of them: *done if they are enough. */
static bool rows_of(const ByBest *b, Expr *keys, bool all, RowSink *sink, size_t *got, bool *done) {
    Arena *a = b->ctx->arena;
    Select *q = best_copy(a, b->s, best_also(a, keys, b->s->where));
    ReadySelect r = *b->r;
    r.of = q;
    EvalCtx ctx = *b->ctx;
    ctx.sel = q;
    RowHold h;
    row_hold(&h, sink, a, r.ncols);
    const bool ok = ready_rows(q, &r, &ctx, b->limit, b->offset, &h.sink);
    *got = h.rows.len;
    if (ok && ((int64_t)h.rows.len == b->limit || all)) return *done = true, row_hold_give(&h);
    row_hold_free(&h);
    anew(b, &ctx);
    return ok;
}

static bool by_best(const ByBest *b, RowSink *sink, bool *done) {
    const int64_t wanted = b->limit + b->offset;
    Arena *a = b->ctx->arena;
    if (b->whole) {
        bool known;
        if (!all_known(b, sink, &known)) return *done = true, false;
        if (!known) return true;
    }
    RowHold none;
    row_hold(&none, sink, a, 1);
    bool ok = !b->first || without(b, &none), on = ok && none.rows.len <= MOST;
    for (size_t i = 0; i < none.rows.len && on; i++) on = none.rows.items[i][0].type != VT_NULL; /* (IN does not find these) */
    for (int64_t most = wanted + 8; ok && on && !*done && most <= (b->cold ? MOST_COLD : MOST + 8);) {
        RowHold h;
        row_hold(&h, sink, a, 2);
        ok = groups(b, most, &h);
        size_t n = h.rows.len;
        const bool all = (int64_t)n < most;
        const bool more = !all && h.rows.items[n - 1][1].type == VT_NULL; /* (as good as the rows without any) */
        while (!all && n && value_compare(h.rows.items[n - 1][1], h.rows.items[h.rows.len - 1][1]) == 0) n--; /* (others may be as good) */
        h.rows.len = n;
        for (size_t i = 0; i < none.rows.len; i++) vec_push(&h.rows, none.rows.items[i]);
        size_t got = 0;
        if (ok && !more && h.rows.len) ok = rows_of(b, best_key_in(a, b->key, &h, h.rows.len), all && b->first, sink, &got, done);
        const int64_t needed = (int64_t)(n + 1) * 2 * wanted / (int64_t)(got + 1); /* (if the next ones are as many of those asked for) */
        most = most * 8 > needed ? most * 8 : needed;
        row_hold_free(&h);
        on = !all;
    }
    row_hold_free(&none);
    *done = *done || !ok;
    return ok;
}

/* sub, SELECT x … ORDER BY x LIMIT 1, as SELECT min(x) …; NULL: it is something else. */
static Select *as_least(Arena *a, const Select *sub, bool *whole) {
    if (sub->norder != 1 || !sub->limit || sub->limit->kind != EX_LITERAL || sub->limit->lit.type != VT_INT || sub->limit->lit.u.i != 1) return NULL;
    if (sub->offset || sub->distinct || sub->ngroup || sub->having || sub->nwin || sub->compound || !sub->order_ref || sub->order_ref[0] != 0) return NULL;
    Expr *x = sub->cols[0].e, *best = arena_alloc(a, sizeof *best);
    const OrderTerm *o = &sub->order[0];
    if (agg_find(x) || has_window(x) || expr_collation(x)) return NULL;
    *best = (Expr){.kind = EX_FUNC, .name = o->desc ? "max" : "min", .args = arena_alloc(a, sizeof *best->args), .nargs = 1, .off = x->off, .end = x->end};
    best->args[0] = x;
    Select *q = best_copy(a, sub, sub->where);
    q->cols = arena_alloc(a, sizeof *q->cols);
    q->cols[0] = (ResultCol){best, NULL, "best"};
    q->order = NULL;
    q->norder = 0;
    q->limit = NULL;
    *whole = o->nulls ? o->nulls == 1 : !o->desc;
    return q;
}

/* sub with the conditions of its inner join in WHERE. */
static Select *joined(Arena *a, Select *sub) {
    const FromItem *it = &sub->from[1];
    if (sub->nfrom != 2 || !it->on || (it->join != JOIN_INNER && it->join != JOIN_CROSS)) return sub;
    Select *q = best_copy(a, sub, best_also(a, it->on, sub->where));
    q->from = arena_alloc(a, sizeof *q->from * 2);
    memcpy(q->from, sub->from, sizeof *q->from * 2);
    q->from[1].on = NULL;
    return q;
}

bool best_by_sub(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool *done) {
    const Db *db = ctx->db;
    const SourceList *sl = r->sl;
    *done = false;
    if (r->grouped || !r->ref || !s->norder || s->distinct || r->wins.len || ctx->parent || s->correlated || s->outer_aggs || db->dry || db->plan || db->changing || !db->memo || sl->n != 1) return true;
    const Expr *by = r->ref[0] >= 0 ? r->rcs[r->ref[0]].e : s->order[0].e;
    const Table *t = sl->src[0].t;
    if (by->kind != EX_SUBQUERY || by->rown || by->subcol || by->sub->ncols != 1 || !expr_names_distance(by->sub->cols[0].e) || limit < 1 || limit > MOST || offset > MOST - limit) return true;
    if (table_rows(t) <= LARGE_TABLE_ROWS || t->fts || t->gen || t->auto_index) return true;
    if (!by->sub->ran && !check_unrun(ctx, (Expr *)by)) return *done = true, false;
    ByBest b = {.s = s, .r = r, .ctx = ctx, .limit = limit, .offset = offset, .sub = by->sub};
    Select *sub = by->sub, *least = as_least(ctx->arena, sub, &b.whole);
    if (least) sub = least;
    b.sub = sub = joined(ctx->arena, sub);
    Table *of = NULL, *t2 = NULL;
    if (sub->nfrom == 1 || sub->nfrom == 2) of = sub_table(ctx, sub, 0);
    if (sub->nfrom == 2) t2 = sub_table(ctx, sub, 1);
    if (!of || (!t2 && sub->nfrom == 2) || !sub->correlated || sub->no_memo || sub->nouter != 1 || !sub_key(ctx, sub, &b.k) || b.k.coll) return true;
    Score x;
    const Expr *e = sub->cols[0].e;
    const Source src[2] = {{.t = of}, {.t = t2, .base = of->ncols + 1}};
    const SourceList list = {.src = (Source *)src, .n = sub->nfrom, .width = of->ncols + 1 + (t2 ? t2->ncols + 1 : 0)};
    if (!score_of(ctx, e, &x) || !x.agg || x.down != s->order[0].desc || !best_takes_nearest(ctx, &list, x.agg)) return true;
    const int in = b.k.in->aff, out = b.k.out->aff;
    if (!((in >= AFF_NUMERIC && out >= AFF_NUMERIC) || (in == AFF_TEXT && out == AFF_TEXT))) return true;
    b.key = arena_alloc(ctx->arena, sizeof *b.key);
    *b.key = *b.k.out;
    b.key->depth = b.key->star_depth = b.key->star_out = 0;
    b.cold = table_cold(of) || (t2 && table_cold(t2));
    b.first = s->order[0].nulls ? s->order[0].nulls == 1 : !s->order[0].desc;
    return by_best(&b, sink, done);
}
