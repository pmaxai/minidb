/* Joins with ORDER BY … LIMIT by a column of one of the tables: the first
 * rows of that table in this order lead, the others are looked up for them;
 * four times as many while too few come through. All rows that are equal in
 * the column to the last one are taken, too, so what comes through is what
 * comes first. A table still in the file: cold_join.c reads only these rows
 * (Scan.lead). One in memory of which the join would visit every row: they are
 * found by a scan of that table alone (Scan.outer), with which the loops begin
 * then, whatever the plan was. */
#include "cold.h"
#include "colindex.h"
#include "nearcap.h"
#include "select_int.h"

#include <stdlib.h>
#include <string.h>

enum { MOST = 1000, /* rows wanted */
       SMALL = 4096 }; /* (rows that are equal come as SQLite's plan has them up to here: covering.c) */

/* Is column c of t (its number of columns: the rowid) different for each row? */
static bool unique(const Table *t, int c) {
    if (c == t->ncols || c == t->ipk) return true;
    for (size_t i = 0; i < t->keys.len; i++) {
        if (t->keys.items[i].n == 1 && t->keys.items[i].cols[0] == c && !key_coll(t, &t->keys.items[i], 0)) return true;
    }
    return false;
}

/* The source that leads for the order of e, *col its column; -1: none can. */
int lead_source(const Select *s, const SourceList *sl, const Expr *e, const EvalCtx *ctx, int64_t most, int *col) {
    if (!sl->n || ((const Db *)ctx->db)->plan || most < 1 || most > MOST) return -1;
    if (sl->n == 1 && !sl->src[0].t->origin) return -1; /* (in memory a scan in the order stops early by itself) */
    for (int k = 0; k < sl->n && e->kind != EX_COLUMN && !e->konst; k++) { /* (an item of an index in the file) */
        Table *t = sl->src[k].t;
        if (!t->origin || t->origin->part || t->cold_work || !t->xindexes.len || (k && s->from[k].join == JOIN_LEFT) || !access_local_to(sl, k, e)) continue;
        *col = ORDER_ITEM;
        return ix_has_item(ctx, t, access_rebased(ctx->arena, e, &sl->src[k])) ? k : -1;
    }
    if (e->kind != EX_COLUMN || e->depth) return -1;
    const int k = access_src_of_col(sl, e->col);
    if (k < 0 || (k && s->from[k].join == JOIN_LEFT)) return -1;
    const Table *t = sl->src[k].t;
    *col = access_level_col(sl, k, e);
    if (t->origin ? t->origin->part || t->cold_work : t->gen || t->stream || (t->rows.len <= SMALL && !(unique(t, *col) && t->rows.len >= 64))) return -1;
    return k;
}

/* What ORDER BY's first term is; NULL: there is none, or one with NULLS …. */
const Expr *lead_term(const Select *s, const ResultCol *rcs, const int *ref) {
    if (!s->norder || s->order[0].nulls) return NULL;
    return ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
}

bool order_then_rowid(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, int k) {
    const Table *t = sl->src[k].t;
    if (s->norder == 1) return true; /* (then as they come) */
    if (s->order[0].desc != s->order[1].desc || t->norowid) return false;
    const Expr *e = ref[1] >= 0 ? rcs[ref[1]].e : s->order[1].e;
    if (e->kind != EX_COLUMN || e->depth) return false;
    const int c = sl->n == 1 && e->col == -1 ? t->ncols : access_level_col(sl, k, e);
    return c >= 0 && (c == t->ncols || c == t->ipk);
}

/* values: the rows with so many values of e will be needed; ties: … or only `take` rows (order_then_rowid). */
static bool lead_with(Scan *sc, const Select *s, const Expr *e, bool desc, int k, int col, int64_t take, bool ties, int64_t values) {
    if ((uint64_t)take > sc->sl->src[k].t->origin->root_rows / 16) return false;
    sc->lead = 1 + k;
    sc->lead_rows = take;
    sc->order_by = col;
    sc->order_e = col == ORDER_ITEM ? access_rebased(sc->ctx->arena, e, &sc->sl->src[k]) : NULL;
    sc->order_coll = expr_collation(e);
    sc->last_rows = desc;
    sc->order_ties = ties;
    if (s->where || ties || col == sc->sl->src[k].t->ncols || col == sc->sl->src[k].t->ipk) return true;
    Scan *x = access_alone(sc, k); /* (all rows with these values: are they many?) */
    x->first_rows = take;
    x->last_rows = desc;
    x->order_by = col;
    x->order_e = sc->order_e;
    x->order_coll = sc->order_coll;
    if (!cold_order_wide(x, sc->sl->src[k].t->origin, values)) return true;
    sc->lead = 0;
    sc->order_by = -1;
    return false;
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

/* The first `take` rows of source k by its column e, among those that satisfy
 * sc's conditions on it alone; false: no use (few rows pass anyway), or not to
 * be had (*ok: no error). */
static bool find_first(Scan *sc, int k, const Expr *e, bool desc, int64_t take, First *f, bool *ok) {
    const Table *t = sc->sl->src[k].t;
    Arena *a = sc->ctx->arena;
    const size_t few = (size_t)take * 4;
    Scan *o = access_alone(sc, k);
    const Expr *own = access_own_terms(sc, k);
    if (sc->keyed && k == (sc->ord ? sc->ord[0] : 0)) { /* (those that find no partner do not lead) */
        Expr *both = arena_alloc(a, sizeof *both);
        *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = (Expr *)own, .b = (Expr *)sc->keyed};
        own = own ? both : sc->keyed;
    }
    *f = (First){.o = o, .own = own, .e = access_rebased(a, e, &sc->sl->src[k]), .take = (size_t)take, .most = few + 1024};
    f->by = (OrderTerm){.e = (Expr *)f->e, .desc = desc};
    f->ix = arena_alloc_raw(a, sizeof *f->ix * (f->most + 1));
    const Select q = {.where = (Expr *)f->own, .order = &f->by, .norder = 1};
    const int ref = -1;
    scan_narrow(o, f->own);
    if (o->failed || o->done || t->rows.len <= few) return false;
    if (o->narrowed && (o->ix ? o->ix_n : o->end - o->next) <= few) return false; /* (few rows anyway) */
    bool sorted = presorted_index(&q, o->sl, NULL, &ref, o, o->ctx);
    if (!sorted && !scan_col_topk(o, &q, NULL, &ref, take)) return false;
    sorted = sorted || (!o->ix && presorted_scan(&q, o->sl, NULL, &ref, o, o->ctx));
    if (!sorted) scan_top_keys(o, (Expr *)f->own, f->e, &f->by, take, TOP_EQUALS); /* (then few are left to be looked at) */
    return sorted ? take_sorted(f, ok) : take_best(f, ok);
}

/* … are the rows of the join's outermost table. */
static void lead_on(Scan *sc, int k, const First *f) {
    Scan *lead = access_alone(sc, k);
    const Table *t = sc->sl->src[k].t;
    if (f->e->kind == EX_COLUMN && (f->e->col < 0 || f->e->col == t->ipk)) u32_sort(f->ix, f->n); /* (sorted_prefix knows that order, whatever the direction) */
    lead->ix = f->ix;
    lead->ix_n = f->n;
    lead->narrowed = lead->exact = true;
    sc->outer = lead;
    sc->by_outer = 0;
    sc->semi = NULL;
    sc->semi_ix = NULL;
}

/* Is k the outermost table of the narrowed join sc? */
static bool outermost(const Scan *sc, int k) {
    const Table *t = sc->sl->src[k].t;
    return !sc->done && !sc->failed && !sc->rj && !t->origin && !t->stream && (sc->ord ? sc->ord[0] : 0) == k && !(sc->fills && sc->fills[k]);
}

/* So many of k's rows may lead: more take as long as all of them. (In the order
 * of an index on e no others are looked at.) */
static bool may_lead(const Scan *sc, int k, const Expr *e, int64_t take) {
    const Table *t = sc->sl->src[k].t;
    const int c = access_level_col(sc->sl, k, e);
    return (uint64_t)take <= t->rows.len / (c >= 0 && c < t->ncols && !expr_collation(e) && colidx_of(t, c) ? 4 : 16);
}

/* The join sc, narrowed already, is to visit only the first `take` rows of
 * source k by its column e: false if that is no use, sc is as it was then
 * (or sc->failed). *all: these are all there are. */
static bool lead_memory(Scan *sc, int k, const Expr *e, bool desc, int64_t take, bool *all) {
    if (!outermost(sc, k) || !may_lead(sc, k, e, take)) return false;
    const size_t few = (size_t)take * 4;
    if ((sc->outer && sc->outer->narrowed && sc->outer->ix_n <= few && sc->outer->ix) || (sc->semi_ix && sc->semi_n <= few)) return false;
    First f;
    bool ok = true;
    if (!find_first(sc, k, e, desc, take, &f, &ok)) {
        sc->failed = !ok;
        return false;
    }
    lead_on(sc, k, &f);
    *all = f.all;
    return true;
}

/* Is a source of the join still in the file? */
static bool any_cold(const SourceList *sl) {
    for (int k = 0; k < sl->n; k++) {
        if (sl->src[k].t->origin && !sl->src[k].t->cold_work) return true;
    }
    return false;
}

/* The join sc as SQLite's loops go through it, if that may show: a value of
 * the column that leads finds several rows of a small table. NULL: not. */
static const Scan *as_planned(const Scan *sc, const Expr *where, int k) {
    bool small = false;
    for (int i = 0; i < sc->sl->n; i++) {
        const Table *t = sc->sl->src[i].t;
        small = small || (i != k && !t->origin && !t->gen && t->rows.len > 1 && t->rows.len < LARGE_TABLE_ROWS);
    }
    if (!small) return NULL;
    Scan *was = arena_alloc(sc->ctx->arena, sizeof *was);
    EvalCtx own = *sc->ctx; /* (sc may be running: its row stays) */
    scan_init(was, sc->sl, sc->items, &own);
    access_plan_order(was, where);
    was->ctx = NULL;
    return was;
}

/* The same before the join is narrowed, when other tables are still in the
 * file: what is read of them goes by these rows (Scan.led). was: as_planned
 * (NULL: not asked for yet). */
static bool lead_mixed(Scan *sc, const Expr *where, int k, const Expr *e, bool desc, int64_t take, const Scan *was, bool *all) {
    if ((uint64_t)take > sc->sl->src[k].t->rows.len / 4 || !bind_unrun(sc->ctx)) return false;
    access_terms(sc, where);
    if (!sc->terms || sc->fills[k]) return false;
    First f;
    bool ok = true;
    if (!find_first(sc, k, e, desc, take, &f, &ok)) {
        sc->failed = !ok;
        return false;
    }
    sc->first = sc->led = k + 1;
    sc->led_ix = f.ix;
    sc->led_n = f.n;
    sc->led_was = was ? was : as_planned(sc, where, k);
    scan_narrow(sc, where);
    sc->led_was = NULL;
    if (!outermost(sc, k)) return false;
    lead_on(sc, k, &f);
    *all = f.all;
    return true;
}

/* The join sc as lead_memory has it; if its loops begin with another table
 * than k, of which many rows are to be read, then with k after all. */
static bool lead_first(Scan *sc, const Expr *where, int k, const Expr *e, bool desc, int64_t take, bool *all) {
    if (lead_memory(sc, k, e, desc, take, all)) return true;
    if (sc->failed || sc->done || sc->rj || outermost(sc, k) || !may_lead(sc, k, e, take)) return false;
    const int o = sc->ord ? sc->ord[0] : 0;
    const Table *t = sc->sl->src[o].t;
    if (t->origin || t->stream || t->gen || t->fts || sc->sl->src[k].t->fts) return false;
    double read = (double)t->rows.len * own_share(sc, o); /* (so many rows are joined now) */
    if (sc->outer && sc->outer->narrowed && sc->outer->ix && (double)sc->outer->ix_n < read) read = (double)sc->outer->ix_n;
    if (sc->semi_ix && (double)sc->semi_n < read) read = (double)sc->semi_n;
    if (read < (double)take * 16) return false;
    const Scan was = *sc;
    scan_init(sc, was.sl, was.items, was.ctx);
    sc->can_cover = was.can_cover;
    sc->can_stream = was.can_stream;
    if (lead_mixed(sc, where, k, e, desc, take, &was, all)) return true;
    const bool failed = sc->failed;
    *sc = was;
    sc->failed = failed;
    sc->ctx->row = sc->wide;
    return false;
}

/* The rows of sc go into c; *some: enough for `most`, or all there are (all). */
static bool collect_led(Scan *sc, Select *s, const ReadySelect *r, Collector *c, int64_t most, bool all, bool *some) {
    EvalCtx *ctx = sc->ctx;
    bool ok = true, sorted = false;
    const int prefix = c->k ? sorted_prefix(s, sc->sl, r->rcs, r->ref, sc, ctx, most, &sorted) : 0;
    while (ok && scan_next(sc, &ok)) {
        bool pass = true;
        if (!sc->exact) ok = scan_where_ok(sc, ctx, s->where, &pass);
        if (ok && pass) ok = collect_row(c);
        if (ok && pass && (sorted ? (int64_t)c->rows.len >= most : prefix && collector_past(c, prefix))) break;
    }
    *some = all || (int64_t)c->rows.len >= most;
    return ok;
}

/* Is each subquery in e the values of a list, the same for all rows? */
static bool subs_fixed(const Expr *e) {
    if (!e) return true;
    if (e->sub && (e->sub->correlated || e->kind != EX_IN)) return false;
    if (!subs_fixed(e->a) || !subs_fixed(e->b) || !subs_fixed(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!subs_fixed(e->args[i])) return false;
    }
    return true;
}

const Expr *lead_own_terms(const Scan *sc, int k) {
    const Expr *own = access_own_terms(sc, k);
    return subs_fixed(own) ? own : access_own_plain(sc, k);
}

/* About so many of k's rows, the first ones, it takes until `most` come through
 * the join, as far as the other tables' own conditions tell; 0: too many, or
 * not to be told. */
int64_t lead_rows_needed(const Select *s, const SourceList *sl, EvalCtx *ctx, int k, int64_t most) {
    enum { MORE = 2, SHARE = 64 };
    if (!bind_unrun(ctx)) return 0;
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    if (sc.rj) return 0;
    if (access_reorders(&sc)) access_drop_fills(&sc, s->where);
    access_terms(&sc, s->where);
    double share = 1;
    for (int i = 0; i < sl->n; i++) {
        const Table *t = sl->src[i].t;
        if (t->gen || t->stream || t->fts || sl->src[i].lateral) return 0;
        if (i == k || sc.fills[i]) continue;
        share *= share_kept(ctx, &sl->src[i], lead_own_terms(&sc, i));
    }
    const Table *t = sl->src[k].t;
    const double need = (double)most * MORE / share, rows = t->origin ? (double)t->origin->root_rows : (double)t->rows.len;
    return need > rows / SHARE ? 0 : need > (double)lead_take(most) ? (int64_t)need : lead_take(most);
}

int lead_join(Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t most, Collector *c) {
    int col = -1;
    const SourceList *sl = r->sl;
    const Expr *e = lead_term(s, r->rcs, r->ref);
    if (c->keep || r->embeds || !e) return 0;
    const int k = lead_source(s, sl, e, ctx, most, &col);
    if (k < 0) return 0;
    const bool mixed = !sl->src[k].t->origin, desc = s->order[0].desc;
    if (sl->n == 1 && !s->distinct && cold_plain(s->where)) return 0; /* (cold_first_rows, passing_by_order) */
    const int64_t begin = any_cold(sl) ? lead_take(most) : lead_rows_needed(s, sl, ctx, k, most);
    for (int64_t take = begin; take; take = sl->n == 1 && take > begin * 4 ? 0 : take * 4) {
        Scan sc;
        bool some = false, all = false;
        scan_init(&sc, sl, s->from, ctx);
        sc.can_stream = sc.lead_only = !mixed;
        sc.lead_more = take > lead_take(most);
        bool leads;
        if (mixed) {
            leads = lead_mixed(&sc, s->where, k, e, desc, take, NULL, &all);
        } else {
            if (lead_with(&sc, s, e, desc, k, col, take, order_then_rowid(s, sl, r->rcs, r->ref, k), 1)) scan_narrow(&sc, s->where);
            leads = sc.lead;
            all = sc.lead_all;
            if (leads && desc && s->norder == 1 && sl->n > 1 && !sc.outer && !sc.semi_ix && sc.cover_src < 0 && (sc.ord ? sc.ord[0] : 0) == k) sc.rev0 = true; /* (equal rows as from the end of the index) */
        }
        if (sc.failed || (leads && !collect_led(&sc, s, r, c, most, all, &some))) return -1;
        if (some) return 1;
        collector_free(c); /* too few came through the join */
        collector_init(c, s, r->rcs, r->ncols, r->ref, ctx, most, 0);
        cold_unfill(&sc);
        if (!leads) return 0;
    }
    return 0;
}

/* … by the rowids of source k. */
static int lead_by(const Select *s, const ReadySelect *r, EvalCtx *ctx, int k, int64_t limit, int64_t offset, RowSink *sink) {
    const Source *src = &r->sl->src[k];
    Arena *a = ctx->arena;
    if (src->t->fts || src->t->gen || src->t->stream) return 0;
    Select *t = arena_alloc(a, sizeof *t);
    Expr *id = arena_alloc(a, sizeof *id);
    int *ref = arena_alloc(a, sizeof *ref);
    *id = (Expr){.kind = EX_COLUMN, .name = "rowid", .col = src->base + src->t->ncols, .aff = AFF_INTEGER};
    *t = *s;
    t->order = arena_alloc(a, sizeof *t->order);
    t->order[0].e = id;
    t->norder = 1;
    ref[0] = -1;
    ReadySelect by = *r;
    by.of = t;
    by.ref = ref;
    EvalCtx in = *ctx;
    in.sel = t;
    Collector c;
    collector_init(&c, t, r->rcs, r->ncols, ref, &in, limit, offset);
    int got = lead_join(t, &by, &in, limit + offset, &c);
    if (got > 0 && !collector_finish(&c, limit, offset, sink)) got = -1;
    collector_free(&c);
    return got;
}

int lead_plain(const Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink) {
    const SourceList *sl = r->sl;
    const Db *db = ctx->db;
    if (sl->n < 2 || limit < 1 || limit > MOST - offset || r->embeds || s->correlated || s->norder || !any_cold(sl) || db->plan || db->dry) return 0;
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    if (sc.rj || !bind_unrun(ctx)) return sc.rj ? 0 : -1;
    access_terms(&sc, s->where);
    access_plan_order(&sc, s->where);
    /* the table that SQLite's loops begin with, or else the one that ours do */
    const int own = sc.ord ? sc.ord[0] : 0, its = sc.sqlite_ord ? sc.sqlite_ord[0] : own;
    const int got = lead_by(s, r, ctx, its, limit, offset, sink);
    return got || own == its ? got : lead_by(s, r, ctx, own, limit, offset, sink);
}

/* So many rows have the first `most` values of column col, which is all that
 * is asked for (a DISTINCT of it, or groups by it). */
static int64_t rows_of_keys(const Table *t, int col, int64_t most, Arena *a) {
    const double rows = (double)most * own_per_key(t, col, a);
    return rows < (double)lead_take(most) ? lead_take(most) : rows > (double)t->rows.len ? (int64_t)t->rows.len : (int64_t)rows;
}

int lead_scan(Scan *sc, Select *s, const ReadySelect *r, int64_t most, Collector *c) {
    int col = -1;
    EvalCtx *ctx = sc->ctx;
    const Expr *e = lead_term(s, r->rcs, r->ref);
    const int k = c->keep || r->embeds || !e ? -1 : lead_source(s, r->sl, e, ctx, most, &col);
    if (k < 0) return 0;
    const Table *t = r->sl->src[k].t;
    if (t->origin || col < 0) return 0;
    if (!s->distinct && (col == t->ncols || col == t->ipk || colidx_of(t, col))) return 0; /* (the join itself comes in this order) */
    const Scan as = *sc;
    bool all, some = false;
    const int64_t begin = s->distinct && r->ncols == 1 ? rows_of_keys(t, col, most, ctx->arena) : lead_take(most);
    for (int64_t take = begin; lead_first(sc, s->where, k, e, s->order[0].desc, take, &all); take *= 4) {
        if (!collect_led(sc, s, r, c, most, all, &some)) return -1;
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

/* Outside of aggregates e reads only columns of source k (-1: none) and those
 * that GROUP BY names. */
static bool fixed_by(const Expr *e, const Select *s, const SourceList *sl, int k) {
    if (!e || aggregate_kind(e) != AGG_NONE) return true;
    if (e->kind == EX_STAR || e->sub || e->win) return false;
    for (int i = 0; i < s->ngroup; i++) {
        if (e->kind != EX_COLUMN && e->kind == s->group[i]->kind && expr_same(e, s->group[i])) return true;
    }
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
    const Expr *e = !l->take ? NULL : s->norder ? lead_term(s, rcs, ref) : s->ngroup == 1 ? s->group[0] : NULL;
    bool desc = s->norder && s->order[0].desc;
    const int k = e ? lead_source(s, sl, e, sc->ctx, most, &col) : -1;
    if (k < 0) return;
    const Table *t = sl->src[k].t;
    if (!s->norder && sl->n == 1) { /* (an index with DESC) */
        Scan as;
        scan_init(&as, sl, s->from, sc->ctx);
        const GroupOrder *o = access_row_order(&as, s->where).groups;
        desc = o && o->n && o->desc[0];
    }
    bool one = false, by = false; /* GROUP BY has k's rowid: a group is of one row of k; … has e: of rows that are all taken */
    for (int i = 0; i < s->ngroup && !one; i++) {
        const int c = access_level_col(sl, k, s->group[i]);
        one = c >= 0 && (c == t->ncols || c == t->ipk);
        by = by || ((col == ORDER_ITEM ? expr_same(s->group[i], e) : c >= 0 && c == col) && expr_collation(s->group[i]) == expr_collation(e));
    }
    const int of = one ? k : -1;
    if ((!one && !by) || !fixed_by(s->having, s, sl, of)) return;
    if (!one && s->ngroup == 1 && !t->origin && l->take == lead_take(most)) l->take = rows_of_keys(t, col, most, sc->ctx->arena);
    for (int i = 0; i < ncols; i++) {
        if (!fixed_by(rcs[i].e, s, sl, of)) return;
    }
    for (int i = 0; i < s->norder; i++) {
        if (ref[i] < 0 && !fixed_by(s->order[i].e, s, sl, of)) return;
    }
    if (t->origin) {
        if (!lead_with(sc, s, e, desc, k, col, l->take, false, one ? 1 : most)) return;
        sc->lead_more = l->take > lead_take(most);
        scan_narrow(sc, s->where);
        l->narrowed = true;
        l->part = sc->lead && !sc->lead_all;
        return;
    }
    bool all = false;
    scan_narrow(sc, s->where);
    l->narrowed = true;
    l->leads = lead_first(sc, s->where, k, e, desc, l->take, &all);
    l->part = l->leads && !all;
}

/* ---- loops in another order than SQLite's ---- */

bool join_sorted(const Select *s, const ReadySelect *r, EvalCtx *ctx, Scan *sc, int64_t limit, int64_t offset, RowSink *sink) {
    const SourceList *sl = r->sl;
    Arena *a = ctx->arena;
    const int n = s->norder + (s->distinct ? 0 : sl->n); /* (DISTINCT: the ORDER BY covers the rows) */
    Select *t = arena_alloc(a, sizeof *t);
    *t = *s;
    t->norder = n;
    t->order = arena_alloc(a, sizeof *t->order * (size_t)n);
    int *ref = arena_alloc(a, sizeof *ref * (size_t)n);
    for (int i = 0; i < s->norder; i++) {
        t->order[i] = s->order[i];
        ref[i] = r->ref[i];
    }
    for (int L = 0; s->norder + L < n; L++) {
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
        if (!sc->exact) ok = scan_where_ok(sc, ctx, s->where, &pass);
        if (ok && pass) ok = collect_row(&c);
    }
    ok = ok && collector_finish(&c, limit, offset, sink);
    collector_free(&c);
    return ok;
}
