/* The nearest rows of one table for each row of another (select_int.h):
 * SELECT q.id, c.id, row_number() OVER (PARTITION BY q.id ORDER BY
 * vec_distance_cosine(c.v, q.v)) AS rn FROM queries q, chunks c … WHERE rn
 * <= 5. For each row of q the best of c are found as by ORDER BY distance
 * LIMIT 5 (vector index, int8 copy; jointopk.c), not from the distances of
 * all pairs. Only if a partition is one row of q, and the conditions that tie
 * the two tables together are c.id <> q.id (then no other row of c can be
 * among the first), or an equality with an indexed column of c, c.topic =
 * q.topic: that is a condition of each search. */
#include "cold.h"
#include "colindex.h"
#include "exec_int.h"
#include "select_int.h"

#include <string.h>

/* One of the two tables by itself. */
typedef struct Side {
    Source src;
    SourceList list;
    EvalCtx ctx;
    Scan sc;
    const Expr *own; /* its conditions, as a query of it alone has them, */
    const Expr *now; /* … and those of the current search */
    const FromItem *item;
} Side;

enum { MOST_OUT = 4, MOST_TIES = 4 };

struct Nearest {
    EvalCtx *ctx;   /* the query's; its row is */
    Value *wide;    /* … this one */
    Side of, near;  /* q, c */
    size_t base[2]; /* where their values are in it */
    int b;          /* near's number */
    const SourceList *sl;
    const Expr *e;  /* the distance, … */
    int side;       /* … the argument that is of q */
    JoinTopk j;
    Arena a;        /* one search's memory */
    ArenaMark empty;
    const Expr *out[MOST_OUT]; /* conditions on both, */
    int nout;                  /* so many */
    const Expr *tie[MOST_TIES]; /* … equalities that each search takes along */
    int ntie;
    bool on;        /* near has rows for the current one of `of` */
};

/* e as the distance between a vector column of source b and v, the value in
 * a column of the other source, in a query of b alone. */
static const Expr *distance_from(const SourceList *sl, int b, const Expr *e, int side, Value v, Arena *a) {
    Expr *d = access_rebased(a, e, &sl->src[b]), *at = d->args[side];
    *at = (Expr){.kind = EX_LITERAL, .off = at->off, .lit = v, .konst = true};
    return d;
}

/* Is e such a distance? *side: which argument is the other source's. */
static bool is_distance(const SourceList *sl, int b, const Expr *e, int *side, Arena *a) {
    const Table *t = sl->src[b].t;
    if (e->kind != EX_FUNC || e->nargs != 2) return false;
    for (*side = 0; *side < 2; ++*side) {
        const int col = access_level_col(sl, b, e->args[1 - *side]);
        const Expr *q = e->args[*side], *at;
        int metric, c;
        if (col < 0 || col >= t->ncols || t->cols[col].vec_dims <= 0 || q->kind != EX_COLUMN || q->depth || access_src_of_col(sl, q->col) != 1 - b) continue;
        return vec_distance_term(distance_from(sl, b, e, *side, v_null(), a), &sl->src[b], &metric, &c, &at);
    }
    return false;
}

/* `c.id <> q.id`: takes one row of c, source b, away at most. */
static bool leaves_one_out(const SourceList *sl, int b, const Expr *w) {
    if (w->kind != EX_BINARY || (w->op != OP_NE && w->op != OP_ISNOT) || w->a->kind != EX_COLUMN || w->b->kind != EX_COLUMN) return false;
    const int x = access_level_col(sl, b, w->a), c = x >= 0 ? x : access_level_col(sl, b, w->b);
    return c >= 0 && (c == sl->src[b].t->ncols || c == sl->src[b].t->ipk) && access_level_col(sl, 1 - b, x >= 0 ? w->b : w->a) >= 0;
}

static bool numbers(int aff) { return aff == AFF_INTEGER || aff == AFF_REAL || aff == AFF_NUMERIC; }

/* `c.topic = q.topic`, columns compared as they are, and an index on c's
 * finds its rows: which argument is c's, or -1. */
static int tie_side(const SourceList *sl, int b, const Expr *w) {
    if (w->kind != EX_BINARY || w->op != OP_EQ || w->rown || w->coll || w->a->kind != EX_COLUMN || w->b->kind != EX_COLUMN || w->a->depth || w->b->depth) return -1;
    const int side = access_level_col(sl, b, w->a) >= 0 ? 0 : 1;
    const Table *t = sl->src[b].t;
    const int c = access_level_col(sl, b, side ? w->b : w->a);
    if (c < 0 || c >= t->ncols || c == t->ipk || access_level_col(sl, 1 - b, side ? w->a : w->b) < 0) return -1;
    if (w->a->aff != w->b->aff && !(numbers(w->a->aff) && numbers(w->b->aff))) return -1;
    return colidx_of(t, c) ? side : -1;
}

/* Each condition reads one of the tables, but for some that leave one row out
 * (x->out) and equalities (x->tie), or false. */
static bool apart(const Scan *sc, int b, struct Nearest *x) {
    const Expr *w;
    int from;
    if (!sc->terms) return false;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (!w->konst && (access_local_to(sc->sl, 0, w) || access_local_to(sc->sl, 1, w))) continue;
        if (!w->konst && x->nout < MOST_OUT && leaves_one_out(sc->sl, b, w)) x->out[x->nout++] = w;
        else if (!w->konst && x->ntie < MOST_TIES && tie_side(sc->sl, b, w) >= 0) x->tie[x->ntie++] = w;
        else return false;
    }
    return true;
}

bool nearest_apart(const Scan *sc, int b, int *out) {
    const Expr *w;
    int from;
    *out = 0;
    if (!sc->terms) return false;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (!w->konst && (access_local_to(sc->sl, 0, w) || access_local_to(sc->sl, 1, w))) continue;
        if (w->konst || !leaves_one_out(sc->sl, b, w)) return false;
        ++*out;
    }
    return true;
}

/* near's own conditions and, for the current row of `of`, the ties. False:
 * one is NULL, which equals nothing. */
static bool own_now(struct Nearest *x, const Expr **own) {
    *own = x->near.own;
    for (int i = 0; i < x->ntie; i++) {
        const int side = tie_side(x->sl, x->b, x->tie[i]);
        const Value v = x->wide[(side ? x->tie[i]->a : x->tie[i]->b)->col];
        if (v.type == VT_NULL) return false;
        Expr *eq = access_rebased(&x->a, x->tie[i], &x->sl->src[x->b]), *at = side ? eq->a : eq->b;
        *at = (Expr){.kind = EX_LITERAL, .off = at->off, .lit = v, .konst = true};
        if (!*own) {
            *own = eq;
            continue;
        }
        Expr *and = arena_alloc(&x->a, sizeof *and);
        *and = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = (Expr *)*own, .b = eq, .off = eq->off, .bound = true};
        *own = and;
    }
    return true;
}

/* PARTITION BY's terms make each row of source k a partition: they read no
 * other table, and one is its rowid. */
bool nearest_one_row_each(const SourceList *sl, int k, const OrderTerm *t, int n) {
    bool rowid = false;
    for (int i = 0; i < n; i++) {
        if (!access_local_to(sl, k, t[i].e)) return false;
        const int c = access_level_col(sl, k, t[i].e);
        rowid = rowid || (c >= 0 && (c == sl->src[k].t->ncols || c == sl->src[k].t->ipk));
    }
    return rowid;
}

static void side_init(Side *x, Scan *sc, int k) {
    x->src = sc->sl->src[k];
    x->src.base = 0;
    x->list = (SourceList){.src = &x->src, .n = 1, .width = x->src.t->ncols + 1};
    x->ctx = *sc->ctx;
    x->now = x->own = access_own_terms(sc, k);
    x->item = &sc->items[k];
}

struct Nearest *nearest_begin(Select *s, const SourceList *sl, EvalCtx *ctx, const WinNeed *need) {
    enum { FEW = 256 };
    const Db *db = ctx->db;
    if (sl->n != 2 || need->nby <= need->npart || s->correlated || db->dry) return NULL;
    for (int k = 0; k < 2; k++) {
        const Table *t = sl->src[k].t;
        if (t->origin || t->gen || t->stream || sl->src[k].lateral) return NULL;
    }
    for (int b = 0; b < 2; b++) {
        const size_t rows = sl->src[b].t->rows.len;
        if (rows < FEW || (uint64_t)need->each > rows / 32 || !nearest_one_row_each(sl, 1 - b, need->by, need->npart)) continue;
        const Expr *d = need->by[need->npart].e;
        int side;
        if (!is_distance(sl, b, d, &side, ctx->arena)) continue;
        Scan sc;
        scan_init(&sc, sl, s->from, ctx);
        if (sc.rj || sc.fills[1]) return NULL;
        access_terms(&sc, s->where);
        struct Nearest *x = arena_alloc(ctx->arena, sizeof *x);
        if (!apart(&sc, b, x)) return NULL;
        x->ctx = ctx;
        x->wide = arena_alloc(ctx->arena, sizeof(Value) * (size_t)(sl->width + 1));
        side_init(&x->of, &sc, 1 - b);
        side_init(&x->near, &sc, b);
        x->base[0] = (size_t)sl->src[1 - b].base;
        x->base[1] = (size_t)sl->src[b].base;
        x->sl = sl;
        x->e = d;
        x->side = side;
        x->b = b;
        x->j = (JoinTopk){.src = 0, .take = (size_t)need->each + (size_t)x->nout, .rows = rows, .exact = true}; /* (approximate is only ORDER BY … LIMIT) */
        x->j.order = x->j.by = need->by[need->npart];
        arena_init(&x->a, 1 << 16);
        x->empty = arena_mark(&x->a);
        x->near.ctx.parent = ctx;
        eval_borrow(&x->near.ctx, &x->a);
        scan_init(&x->of.sc, &x->of.list, x->of.item, &x->of.ctx);
        scan_narrow(&x->of.sc, x->of.own);
        plan_note(ctx->db, "NEAREST %lld ROWS OF %s FOR EACH ROW OF %s", (long long)need->each, sl->src[b].name, sl->src[1 - b].name);
        return x;
    }
    return NULL;
}

static void put(struct Nearest *x, int which, const Side *from) {
    Value *to = x->wide + x->base[which];
    const int n = from->src.t->ncols;
    memcpy(to, from->ctx.row, sizeof *to * (size_t)n);
    to[n] = v_int(from->ctx.rowid);
}

/* The next row of a side that satisfies its conditions. */
static bool side_next(Side *x, bool *ok) {
    while (scan_next(&x->sc, ok)) {
        bool keep = true;
        if (!x->sc.exact) *ok = where_ok(&x->ctx, (Expr *)x->now, &keep);
        if (!*ok || keep) return *ok;
    }
    return false;
}

bool nearest_next(struct Nearest *x, bool *ok) {
    Side *near = &x->near;
    for (*ok = true;;) {
        x->ctx->row = x->wide;
        while (x->on && side_next(near, ok)) {
            put(x, 1, near);
            bool keep = true;
            for (int i = 0; i < x->nout && *ok && keep; i++) *ok = where_ok(x->ctx, (Expr *)x->out[i], &keep);
            if (!*ok || keep) return *ok;
        }
        if (!*ok || !side_next(&x->of, ok)) return false;
        put(x, 0, &x->of);
        arena_release(&x->a, x->empty);
        Db *db = x->ctx->db;
        const __typeof__(db->plan) plan = db->plan;
        db->plan = NULL; /* (said once, nearest_begin) */
        x->j.e = distance_from(x->sl, x->b, x->e, x->side, x->wide[x->e->args[x->side]->col], &x->a);
        x->j.order.e = (Expr *)x->j.e;
        bool all;
        const Expr *own;
        x->on = own_now(x, &own);
        scan_init(&near->sc, &near->list, near->item, &near->ctx);
        if (x->on && !join_topk_best(&x->j, &near->sc, own, &all) && !near->sc.failed) {
            scan_init(&near->sc, &near->list, near->item, &near->ctx);
            scan_narrow(&near->sc, own);
        }
        near->now = own;
        db->plan = plan;
    }
}

void nearest_end(struct Nearest *x) {
    if (x) arena_free(&x->a);
}
