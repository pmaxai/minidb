#include "antijoin.h"
#include "colset.h"

enum { OF_LEFT = 1, OF_RIGHT = 2 };

/* e's columns, of the one table of a subquery, are found by their numbers when
 * it binds (their names may be those of a query that was folded into this one). */
void columns_numbered(Expr *e) {
    if (!e) return;
    if (e->kind == EX_COLUMN && !e->depth) {
        e->star = e->col < 0 ? -1 : e->col + 1;
        e->star_src = e->star_depth = e->star_out = 0;
        e->as = NULL;
    }
    columns_numbered(e->a);
    columns_numbered(e->b);
    columns_numbered(e->c);
    for (int i = 0; i < e->nargs; i++) columns_numbered(e->args[i]);
}

/* Does e read nothing but rows of this query's own tables? (One level further
 * down a column of a query around it would be another.) */
static bool own_only(const Expr *e) {
    if (!e || e->konst) return true;
    if (e->sub || (e->kind == EX_COLUMN && e->depth)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!own_only(e->args[i])) return false;
    }
    return own_only(e->a) && own_only(e->b) && own_only(e->c);
}

/* The ON term w as the subquery sees it: the right table's columns are its own,
 * the left one's those of the query around it. */
static Expr *seen_inside(Arena *a, const Expr *w, const Source *right) {
    Expr *e = access_rebased(a, w, right);
    columns_numbered(e);
    if (w->kind != EX_BINARY) return e;
    for (int side = 0; side < 2; side++) {
        const Expr *was = side ? w->b : w->a;
        if (was->kind != EX_COLUMN || was->depth || was->col >= right->base) continue;
        Expr *x = arena_alloc(a, sizeof *x);
        *x = *was;
        x->depth = 1;
        x->star = was->col + 1;
        x->star_src = x->star_out = 0;
        x->star_depth = 1;
        x->as = NULL;
        *(side ? &e->b : &e->a) = x;
    }
    return e;
}

/* `left column = right column`; *in: the right one. */
static bool links(const SourceList *sl, const Expr *w, const Expr **in, const Expr **out) {
    if (w->kind != EX_BINARY || w->op != OP_EQ || w->rown || w->a->kind != EX_COLUMN || w->b->kind != EX_COLUMN) return false;
    const uint32_t a = access_reads(sl, w->a), b = access_reads(sl, w->b);
    *in = a == OF_RIGHT ? w->a : w->b;
    *out = a == OF_RIGHT ? w->b : w->a;
    return (a == OF_RIGHT && b == OF_LEFT) || (a == OF_LEFT && b == OF_RIGHT);
}

/* The column (its number there) of the right table that w wants to be NULL, or -1. */
static int wants_null(const SourceList *sl, const Expr *w) {
    if (w->kind != EX_BINARY || w->op != OP_IS || w->rown || w->b->kind != EX_LITERAL || w->b->lit.type != VT_NULL || w->a->kind != EX_COLUMN) return -1;
    return access_level_col(sl, 1, w->a);
}

static Expr *also(Arena *a, Expr *x, Expr *y) {
    if (!x || !y) return x ? x : y;
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_BINARY, .op = OP_AND, .off = x->off, .end = x->end, .a = x, .b = y, .bound = true};
    return e;
}

/* Does e read the rowid by a name of its own? (Its number in a join is another
 * than in a query of one table.) */
static bool reads_rowid(const Expr *e, int col) {
    if (!e) return false;
    if (e->kind == EX_COLUMN) return e->col == col;
    if (reads_rowid(e->a, col) || reads_rowid(e->b, col) || reads_rowid(e->c, col)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (reads_rowid(e->args[i], col)) return true;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (reads_rowid(e->agg_order[i].e, col)) return true;
    }
    for (int i = 0; e->sub && i < e->sub->nouter; i++) {
        if (reads_rowid(e->sub->outer[i], col)) return true;
    }
    return false;
}

/* e reads the left table alone, and in both queries by the same numbers. */
static bool of_left(const SourceList *sl, const Expr *e) { return !e || (!(access_reads(sl, e) & ~(uint32_t)OF_LEFT) && !reads_rowid(e, sl->src[0].t->ncols)); }

static bool all_of_left(const Select *s, const ReadySelect *r, const SourceList *sl) {
    bool yes = of_left(sl, s->having);
    for (int i = 0; i < r->ncols && yes; i++) yes = of_left(sl, r->rcs[i].e);
    for (int i = 0; i < s->ngroup && yes; i++) yes = of_left(sl, s->group[i]);
    for (int i = 0; i < s->norder && yes; i++) yes = (r->ref && r->ref[i] >= 0) || of_left(sl, s->order[i].e);
    return yes;
}

/* e where the right table has no partner: its columns are NULL. NULL: not to be had so. */
static Expr *without_right(Arena *a, const SourceList *sl, const Expr *e) {
    if (of_left(sl, e)) return (Expr *)e;
    if (e->sub || e->win || e->kind == EX_STAR || e->kind == EX_MATCH || e->kind == EX_FTS_AUX || (e->kind == EX_FUNC && !e->fdef)) return NULL;
    Expr *o = arena_alloc(a, sizeof *o);
    if (e->kind == EX_COLUMN) {
        if (access_reads(sl, e) != OF_RIGHT) return NULL; /* (the left one's rowid by a number of the join) */
        *o = (Expr){.kind = EX_LITERAL, .lit = v_null(), .konst = true, .bound = true, .off = e->off, .end = e->end, .name = e->name, .table = e->table, .aff = e->aff, .coll = e->coll, .has_coll = e->has_coll};
        return o;
    }
    *o = *e;
    if (e->cache) o->cache = &o->cache_store;
    if (e->in) o->in = arena_alloc(a, sizeof *o->in);
    o->a = e->a ? without_right(a, sl, e->a) : NULL;
    o->b = e->b ? without_right(a, sl, e->b) : NULL;
    o->c = e->c ? without_right(a, sl, e->c) : NULL;
    if ((e->a && !o->a) || (e->b && !o->b) || (e->c && !o->c)) return NULL;
    if (e->nargs) o->args = arena_alloc(a, sizeof *o->args * (size_t)e->nargs);
    for (int i = 0; i < e->nargs; i++) {
        if (!(o->args[i] = without_right(a, sl, e->args[i]))) return NULL;
    }
    return o;
}

/* The results and ORDER BY so; false: they are what they were. */
static bool nothing_right(Arena *a, const SourceList *sl, const Select *s, const ReadySelect *r, ResultCol **rcs, OrderTerm **order) {
    *rcs = arena_alloc(a, sizeof **rcs * (size_t)(r->ncols + 1));
    *order = arena_alloc(a, sizeof **order * (size_t)(s->norder + 1));
    for (int i = 0; i < r->ncols; i++) {
        (*rcs)[i] = r->rcs[i];
        if (!((*rcs)[i].e = without_right(a, sl, r->rcs[i].e))) return false;
    }
    for (int i = 0; i < s->norder; i++) {
        (*order)[i] = s->order[i];
        if (r->ref && r->ref[i] >= 0) continue;
        if (!((*order)[i].e = without_right(a, sl, s->order[i].e))) return false;
    }
    return true;
}

/* GROUP BY and HAVING, which bind when the groups are made. */
static bool groups_bound(Select *s, const ReadySelect *r, const EvalCtx *ctx) {
    if (!r->grouped) return true;
    DbError scratch = {0};
    EvalCtx own = *ctx;
    ExprList calls = {0};
    own.err = &scratch;
    if (!r->ref || !group_bind(s, r->sl, r->rcs, r->ncols, r->ref, &own, &calls)) return false;
    vec_free(&calls);
    return true;
}

static Select *partners(Arena *a, const FromItem *it, Expr *where, Expr *link) {
    Expr *one = arena_alloc(a, sizeof *one);
    *one = (Expr){.kind = EX_LITERAL, .lit = v_int(1), .konst = true, .bound = true};
    Select *q = arena_alloc(a, sizeof *q);
    q->cols = arena_alloc(a, sizeof *q->cols);
    q->cols[0] = (ResultCol){one, NULL, "1"};
    q->ncols = 1;
    q->from = arena_alloc(a, sizeof *q->from);
    q->from[0] = *it;
    q->from[0].join = JOIN_INNER;
    q->from[0].on = NULL;
    q->nfrom = 1;
    q->where = where;
    q->ran = q->correlated = true;
    q->outer = arena_alloc(a, sizeof *q->outer);
    q->outer[0] = link;
    q->nouter = 1;
    return q;
}

bool anti_join(Select *s, const ReadySelect *r, EvalCtx *ctx, AntiJoin *x) {
    const SourceList *sl = r->sl;
    const Db *db = ctx->db;
    if (sl->n != 2 || s->from[1].join != JOIN_LEFT || s->from[1].natural || s->from[1].nusing || !s->where || !s->from[1].on || r->wins.len || s->outer_aggs || db->dry || db->plan) return false;
    Table *left = sl->src[0].t, *right = sl->src[1].t;
    const bool plain = !left->fts && !left->gen && !left->stream && !table_cold(left) && !left->auto_index && !sl->src[1].lateral && s->from[1].name && !s->from[1].sub && !s->from[1].is_func;
    if (!plain || table_rows(left) <= LARGE_TABLE_ROWS || (right->origin ? right->origin : right) != sub_table(ctx, &(Select){.from = &s->from[1], .nfrom = 1}, 0)) return false;
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    if (sc.rj) return false;
    access_terms(&sc, s->where);
    Arena *a = ctx->arena;
    const Expr *w, *in = NULL, *out = NULL;
    Expr *inside = NULL, *rest = NULL;
    int from, null = -1;
    for (int i = 0; access_term(&sc, i, &w, &from); i++) {
        if (from != 1) continue;
        const Expr *one, *other;
        const bool link = links(sl, w, &one, &other);
        if ((link && in) || !own_only(w)) return false;
        if (link) in = one, out = other;
        else if (access_reads(sl, w) & ~(uint32_t)OF_RIGHT) return false;
        inside = also(a, inside, seen_inside(a, w, &sl->src[1]));
    }
    if (!in || !of_left(sl, out)) return false;
    for (int i = 0; access_term(&sc, i, &w, &from); i++) {
        if (from) continue;
        const int c = wants_null(sl, w);
        const bool never = c == right->ncols || c == right->ipk || (c >= 0 && (right->cols[c].not_null || c == access_level_col(sl, 1, in)));
        if (c >= 0 && !never) return false;
        if (c >= 0) null = c;
        else if (!of_left(sl, w)) return false;
        else rest = also(a, rest, (Expr *)w);
    }
    if (null < 0 || !groups_bound(s, r, ctx)) return false;
    ResultCol *rcs = r->rcs;
    OrderTerm *order = s->order;
    if (!all_of_left(s, r, sl) && (r->grouped || !nothing_right(a, sl, s, r, &rcs, &order))) return false;
    Expr *key = arena_alloc(a, sizeof *key), *some = arena_alloc(a, sizeof *some), *none = arena_alloc(a, sizeof *none);
    *key = *out;
    *none = (Expr){.kind = EX_UNARY, .op = OP_NOT, .a = some, .off = s->where->off, .end = s->where->end, .bound = true};
    *some = (Expr){.kind = EX_EXISTS, .sub = partners(a, &s->from[1], inside, key), .off = s->where->off, .end = s->where->end, .bound = true};
    x->s = arena_alloc(a, sizeof *x->s);
    *x->s = *s;
    x->s->where = also(a, rest, none);
    x->s->nfrom = 1;
    x->s->order = order;
    x->s->plan = NULL;
    x->s->ready = NULL;
    x->s->by_row = false;
    x->src = sl->src[0];
    x->sl = (SourceList){.src = &x->src, .n = 1, .width = left->ncols + 1};
    x->r = *r;
    x->r.rcs = rcs;
    x->r.of = x->s;
    x->r.sl = &x->sl;
    x->ctx = *ctx;
    x->ctx.scope = &x->sl;
    x->ctx.sel = x->s;
    if (left->origin) return true; /* (from the file: the values of the right table once, as for any NOT EXISTS) */
    NumTerm nt;
    bool all;
    return colcache_terms(&x->ctx, none, left, 0, &nt, 1, &all) == 1 && all;
}
