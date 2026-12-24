/* The nearest rows of one table for each row of another (select_int.h):
 * SELECT q.id, c.id, row_number() OVER (PARTITION BY q.id ORDER BY
 * vec_distance_cosine(c.v, q.v)) AS rn FROM queries q, chunks c … WHERE rn
 * <= 5. For each row of q the best of c are found as by ORDER BY distance
 * LIMIT 5 (vector index, int8 copy; jointopk.c), not from the distances of
 * all pairs. Only if a partition is one row of q, and no condition ties the
 * two tables together (but c.id <> q.id): then no other row of c can be among
 * the first. */
#include "cold.h"
#include "exec_int.h"
#include "select_int.h"

#include <string.h>

/* One of the two tables by itself. */
typedef struct Side {
    Source src;
    SourceList list;
    EvalCtx ctx;
    Scan sc;
    const Expr *own; /* its conditions, as a query of it alone has them */
    const FromItem *item;
} Side;

enum { MOST_OUT = 4 };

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

/* Each condition reads one of the tables, but for some, at most MOST_OUT,
 * that leave one row out: into out. Their number, or -1. */
static int apart(const Scan *sc, int b, const Expr **out) {
    const Expr *w;
    int from, n = 0;
    if (!sc->terms) return -1;
    for (int i = 0; access_term(sc, i, &w, &from); i++) {
        if (!w->konst && (access_local_to(sc->sl, 0, w) || access_local_to(sc->sl, 1, w))) continue;
        if (w->konst || n == MOST_OUT || !leaves_one_out(sc->sl, b, w)) return -1;
        out[n++] = w;
    }
    return n;
}

/* PARTITION BY's terms make each row of source k a partition: they read no
 * other table, and one is its rowid. */
static bool one_row_each(const SourceList *sl, int k, const OrderTerm *t, int n) {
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
    x->own = access_own_terms(sc, k);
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
        if (rows < FEW || (uint64_t)need->each > rows / 32 || !one_row_each(sl, 1 - b, need->by, need->npart)) continue;
        const Expr *d = need->by[need->npart].e;
        int side;
        if (!is_distance(sl, b, d, &side, ctx->arena)) continue;
        Scan sc;
        scan_init(&sc, sl, s->from, ctx);
        if (sc.rj || sc.fills[1]) return NULL;
        access_terms(&sc, s->where);
        struct Nearest *x = arena_alloc(ctx->arena, sizeof *x);
        x->nout = apart(&sc, b, x->out);
        if (x->nout < 0) return NULL;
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
        if (!x->sc.exact) *ok = where_ok(&x->ctx, (Expr *)x->own, &keep);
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
        scan_init(&near->sc, &near->list, near->item, &near->ctx);
        if (!join_topk_best(&x->j, &near->sc, near->own, &all) && !near->sc.failed) {
            scan_init(&near->sc, &near->list, near->item, &near->ctx);
            scan_narrow(&near->sc, near->own);
        }
        db->plan = plan;
        x->on = true;
    }
}

void nearest_end(struct Nearest *x) {
    if (x) arena_free(&x->a);
}
