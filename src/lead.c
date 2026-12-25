/* Joins with ORDER BY … LIMIT by a column of one of the tables: the first
 * rows of that table in this order lead, the others are looked up for them;
 * four times as many while too few come through. All rows that are equal in
 * the column to the last one are taken, too, so what comes through is what
 * comes first. A table still in the file: cold_join.c reads only these rows
 * (Scan.lead). One in memory of which the join would visit every row: they are
 * found by a scan of that table alone (Scan.outer). */
#include "cold.h"
#include "colindex.h"
#include "select_int.h"

#include <stdlib.h>
#include <string.h>

enum { MOST = 1000, /* rows wanted */
       SMALL = 4096 }; /* (rows that are equal come as SQLite's plan has them up to here: covering.c) */

/* The source that leads for the order of e, *col its column; -1: none can. */
static int leader(const Select *s, const SourceList *sl, const Expr *e, const EvalCtx *ctx, int64_t most, int *col) {
    if (sl->n < 2 || ((const Db *)ctx->db)->plan || most < 1 || most > MOST) return -1;
    if (e->kind != EX_COLUMN || e->depth) return -1;
    const int k = access_src_of_col(sl, e->col);
    if (k < 0 || (k && s->from[k].join == JOIN_LEFT)) return -1;
    const Table *t = sl->src[k].t;
    if (t->origin ? t->origin->part || t->cold_work : t->gen || t->stream || t->rows.len <= SMALL) return -1;
    *col = access_level_col(sl, k, e);
    return k;
}

/* What ORDER BY's first term is; NULL: there is none, or one with NULLS …. */
static const Expr *first_term(const Select *s, const ResultCol *rcs, const int *ref) {
    if (!s->norder || s->order[0].nulls) return NULL;
    return ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
}

static bool lead_with(Scan *sc, const Expr *e, bool desc, int k, int col, int64_t take) {
    if ((uint64_t)take > sc->sl->src[k].t->origin->root_rows / 16) return false;
    sc->lead = 1 + k;
    sc->lead_rows = take;
    sc->order_by = col;
    sc->order_coll = expr_collation(e);
    sc->last_rows = desc;
    return true;
}

/* ---- in memory ---- */

typedef struct First {
    Scan *o;            /* the table alone; its rows that satisfy … */
    const Expr *own;    /* … this */
    const Expr *e;      /* the column, */
    OrderTerm by;       /* … and its order */
    size_t take, most;  /* so many rows, and at most so many with their equals (or else: not this way) */
    uint32_t *ix;       /* their positions */
    size_t n;
    bool all;           /* there are no more */
} First;

static int compare_first(const First *f, const Value *a, const Value *b) {
    const SortSpec sp = {&f->by, 1};
    return compare_keys(&sp, a, b);
}

/* The next row that passes and its value in v; false: none, or *ok = false. */
static bool next_first(First *f, Value *v, bool *ok) {
    EvalCtx *ctx = f->o->ctx;
    while (*ok && scan_next(f->o, ok)) {
        bool pass = true;
        if (!f->o->exact) *ok = where_ok(ctx, (Expr *)f->own, &pass);
        if (*ok && pass) return *ok = eval_expr(ctx, f->e, v);
    }
    return false;
}

/* The rows come in the order: the first ones. */
static bool take_sorted(First *f, bool *ok) {
    Value v, last = {0};
    while (next_first(f, &v, ok)) {
        if (f->n >= f->take && compare_first(f, &v, &last) != 0) return true;
        if (f->n == f->most) return false;
        f->ix[f->n++] = (uint32_t)f->o->cur;
        last = v;
    }
    f->all = true;
    return *ok;
}

/* The heap's worst value is on top. */
static void sift(const First *f, Value *h, size_t i, size_t n) {
    for (;;) {
        size_t m = i, l = 2 * i + 1;
        if (l < n && compare_first(f, &h[l], &h[m]) > 0) m = l;
        if (l + 1 < n && compare_first(f, &h[l + 1], &h[m]) > 0) m = l + 1;
        if (m == i) return;
        const Value t = h[i];
        h[i] = h[m];
        h[m] = t;
        i = m;
    }
}

/* … or in any other one: those not after the take-th value. */
static bool take_best(First *f, bool *ok) {
    typedef struct Seen {
        uint32_t at;
        Value v;
    } Seen;
    VEC(Seen) seen = {0};
    Value *h = arena_alloc_raw(f->o->ctx->arena, sizeof *h * f->take), v;
    size_t nh = 0;
    while (next_first(f, &v, ok)) {
        if (nh < f->take) {
            h[nh++] = v;
            for (size_t i = nh / 2; nh == f->take && i-- > 0;) sift(f, h, i, nh);
        } else {
            const int c = compare_first(f, &v, &h[0]);
            if (c > 0) continue;
            if (c < 0) {
                h[0] = v;
                sift(f, h, 0, nh);
            }
        }
        vec_push(&seen, ((Seen){(uint32_t)f->o->cur, v}));
    }
    f->all = nh < f->take;
    bool few = *ok;
    for (size_t i = 0; i < seen.len && few; i++) {
        if (!f->all && compare_first(f, &seen.items[i].v, &h[0]) > 0) continue;
        if (f->n == f->most) few = false;
        else f->ix[f->n++] = seen.items[i].at;
    }
    vec_free(&seen);
    return few;
}

/* The join sc, narrowed already, is to visit only the first `take` rows of
 * source k by its column e: false if that is no use, sc is as it was then
 * (or sc->failed). *all: these are all there are. */
static bool lead_memory(Scan *sc, int k, const Expr *e, bool desc, int64_t take, bool *all) {
    const Table *t = sc->sl->src[k].t;
    if (sc->done || sc->failed || sc->rj || t->origin || t->stream || (sc->ord ? sc->ord[0] : 0) != k || (sc->fills && sc->fills[k])) return false;
    if ((uint64_t)take > t->rows.len / 16) return false;
    const size_t few = (size_t)take * 4;
    if ((sc->outer && sc->outer->narrowed && sc->outer->ix_n <= few && sc->outer->ix) || (sc->semi_ix && sc->semi_n <= few)) return false;
    EvalCtx *ctx = sc->ctx;
    Arena *a = ctx->arena;
    Source *one = arena_alloc(a, sizeof *one);
    *one = sc->sl->src[k];
    one->base = 0;
    SourceList *list = arena_alloc(a, sizeof *list);
    *list = (SourceList){.src = one, .n = 1, .width = t->ncols + 1};
    EvalCtx *oc = arena_alloc(a, sizeof *oc);
    *oc = *ctx;
    Scan *o = arena_alloc(a, sizeof *o);
    First f = {.o = o, .own = access_own_terms(sc, k), .e = access_rebased(a, e, &sc->sl->src[k]), .take = (size_t)take, .most = few + 1024};
    f.by = (OrderTerm){.e = (Expr *)f.e, .desc = desc};
    f.ix = arena_alloc_raw(a, sizeof *f.ix * (f.most + 1));
    const Select q = {.where = (Expr *)f.own, .order = &f.by, .norder = 1};
    const int ref = -1;
    scan_init(o, list, &sc->items[k], oc);
    scan_narrow(o, f.own);
    if (o->failed || o->done) return false;
    if (o->narrowed && (o->ix ? o->ix_n : o->end - o->next) <= few) return false; /* (few rows anyway) */
    bool sorted = presorted_index(&q, list, NULL, &ref, o, oc), ok = true;
    if (!sorted && !scan_col_topk(o, &q, NULL, &ref, take)) return false;
    sorted = sorted || (!o->ix && presorted_scan(&q, list, NULL, &ref, o, oc));
    if (!(sorted ? take_sorted(&f, &ok) : take_best(&f, &ok))) {
        sc->failed = !ok;
        return false;
    }
    Scan *lead = arena_alloc(a, sizeof *lead);
    scan_init(lead, list, &sc->items[k], oc);
    lead->ix = f.ix;
    lead->ix_n = f.n;
    lead->narrowed = lead->exact = true;
    sc->outer = lead;
    sc->by_outer = 0;
    sc->semi = NULL;
    sc->semi_ix = NULL;
    *all = f.all;
    return true;
}

/* The rows of sc go into c; *some: enough for `most`, or all there are (all). */
static bool collect_led(Scan *sc, Select *s, Collector *c, int64_t most, bool all, bool *some) {
    EvalCtx *ctx = sc->ctx;
    bool ok = true;
    while (ok && scan_next(sc, &ok)) {
        bool pass = true;
        if (!sc->exact) ok = where_ok(ctx, s->where, &pass);
        if (ok && pass) ok = collect_row(c);
    }
    *some = all || (int64_t)c->rows.len >= most;
    return ok;
}

int lead_join(Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t most, Collector *c) {
    int col = -1;
    const Expr *e = first_term(s, r->rcs, r->ref);
    const int k = c->keep || r->embeds || !e ? -1 : leader(s, r->sl, e, ctx, most, &col);
    if (k < 0 || !r->sl->src[k].t->origin) return 0;
    for (int64_t take = lead_take(most);; take *= 4) {
        Scan sc;
        bool some = false;
        scan_init(&sc, r->sl, s->from, ctx);
        sc.can_stream = sc.lead_only = true;
        sc.lead_more = take > lead_take(most);
        if (lead_with(&sc, e, s->order[0].desc, k, col, take)) scan_narrow(&sc, s->where);
        if (sc.failed || (sc.lead && !collect_led(&sc, s, c, most, sc.lead_all, &some))) return -1;
        if (some) return 1;
        collector_free(c); /* too few came through the join */
        collector_init(c, s, r->rcs, r->ncols, r->ref, ctx, most, 0);
        cold_unfill(&sc);
        if (!sc.lead) return 0;
    }
}

int lead_scan(Scan *sc, Select *s, const ReadySelect *r, int64_t most, Collector *c) {
    int col = -1;
    EvalCtx *ctx = sc->ctx;
    const Expr *e = first_term(s, r->rcs, r->ref);
    const int k = c->keep || r->embeds || !e ? -1 : leader(s, r->sl, e, ctx, most, &col);
    if (k < 0) return 0;
    const Table *t = r->sl->src[k].t;
    if (t->origin || col < 0 || col == t->ncols || col == t->ipk || colidx_of(t, col)) return 0; /* (the join itself comes in this order) */
    const Scan as = *sc;
    bool all, some = false;
    for (int64_t take = lead_take(most); lead_memory(sc, k, e, s->order[0].desc, take, &all); take *= 4) {
        if (!collect_led(sc, s, c, most, all, &some)) return -1;
        if (some) return 1;
        collector_free(c); /* too few came through the join */
        collector_init(c, s, r->rcs, r->ncols, r->ref, ctx, most, 0);
        scan_init(sc, r->sl, s->from, ctx);
        sc->topk_e = as.topk_e;
        sc->topk_k = as.topk_k;
        sc->topk_last = as.topk_last;
        sc->can_stream = as.can_stream;
        scan_narrow(sc, s->where);
    }
    return sc->failed ? -1 : 0;
}

/* Outside of aggregates e reads only columns of source k and those that
 * GROUP BY names. */
static bool fixed_by(const Expr *e, const Select *s, const SourceList *sl, int k) {
    if (!e || aggregate_kind(e) != AGG_NONE) return true;
    if (e->kind == EX_STAR || e->sub || e->win) return false;
    if (e->kind == EX_COLUMN && !e->depth && access_src_of_col(sl, e->col) != k) {
        int i = 0;
        while (i < s->ngroup && (s->group[i]->kind != EX_COLUMN || s->group[i]->depth || s->group[i]->col != e->col)) i++;
        return i < s->ngroup;
    }
    if (!fixed_by(e->a, s, sl, k) || !fixed_by(e->b, s, sl, k) || !fixed_by(e->c, s, sl, k)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!fixed_by(e->args[i], s, sl, k)) return false;
    }
    return true;
}

void lead_groups(GroupLead *l, Scan *sc, const Select *s, const ResultCol *rcs, int ncols, const int *ref, int64_t most) {
    const SourceList *sl = sc->sl;
    int col = -1;
    l->narrowed = l->leads = false;
    if (l->part) return; /* (grouped once more for another reason: from the rows that are there) */
    /* (without ORDER BY the groups come in the order of their key; of two
     * keys, which is first depends on the loops) */
    const Expr *e = !l->take ? NULL : s->norder ? first_term(s, rcs, ref) : s->ngroup == 1 ? s->group[0] : NULL;
    const bool desc = s->norder && s->order[0].desc;
    const int k = e ? leader(s, sl, e, sc->ctx, most, &col) : -1;
    if (k < 0) return;
    const Table *t = sl->src[k].t;
    bool one = false; /* GROUP BY has k's rowid: a group is of one row of k */
    for (int i = 0; i < s->ngroup && !one; i++) {
        const int c = access_level_col(sl, k, s->group[i]);
        one = c >= 0 && (c == t->ncols || c == t->ipk);
    }
    if (!one || !fixed_by(s->having, s, sl, k)) return;
    for (int i = 0; i < ncols; i++) {
        if (!fixed_by(rcs[i].e, s, sl, k)) return;
    }
    for (int i = 0; i < s->norder; i++) {
        if (ref[i] < 0 && !fixed_by(s->order[i].e, s, sl, k)) return;
    }
    if (t->origin) {
        if (!lead_with(sc, e, desc, k, col, l->take)) return;
        sc->lead_more = l->take > lead_take(most);
        scan_narrow(sc, s->where);
        l->narrowed = true;
        l->part = sc->lead && !sc->lead_all;
        return;
    }
    bool all = false;
    scan_narrow(sc, s->where);
    l->narrowed = true;
    l->leads = lead_memory(sc, k, e, desc, l->take, &all);
    l->part = l->leads && !all;
}

/* ---- loops in another order than SQLite's ---- */

bool join_sorted(const Select *s, const ReadySelect *r, EvalCtx *ctx, Scan *sc, int64_t limit, int64_t offset, RowSink *sink) {
    const SourceList *sl = r->sl;
    Arena *a = ctx->arena;
    const int n = s->norder + sl->n;
    Select *t = arena_alloc(a, sizeof *t);
    *t = *s;
    t->norder = n;
    t->order = arena_alloc(a, sizeof *t->order * (size_t)n);
    int *ref = arena_alloc(a, sizeof *ref * (size_t)n);
    for (int i = 0; i < s->norder; i++) {
        t->order[i] = s->order[i];
        ref[i] = r->ref[i];
    }
    for (int L = 0; L < sl->n; L++) {
        const Source *src = &sl->src[sc->sqlite_ord[L]];
        Expr *id = arena_alloc(a, sizeof *id);
        *id = (Expr){.kind = EX_COLUMN, .name = "rowid", .col = src->base + src->t->ncols, .aff = AFF_INTEGER};
        t->order[s->norder + L] = (OrderTerm){.e = id};
        ref[s->norder + L] = -1;
    }
    Collector c;
    collector_init(&c, t, r->rcs, r->ncols, ref, ctx, limit, offset);
    bool ok = !sc->failed;
    while (ok && limit != 0 && scan_next(sc, &ok)) {
        bool pass = true;
        if (!sc->exact) ok = where_ok(ctx, s->where, &pass);
        if (ok && pass) ok = collect_row(&c);
    }
    ok = ok && collector_finish(&c, limit, offset, sink);
    collector_free(&c);
    return ok;
}
