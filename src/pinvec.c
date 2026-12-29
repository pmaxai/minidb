/* A search whose query vector is not written into it: vec_distance_*(column,
 * x) with x from a scalar subquery ((SELECT emb FROM t WHERE id = 7)), a
 * column of an enclosing query, or of a table of one row in the same FROM
 * (WITH q AS (SELECT embed(…) AS v) … FROM chunks, q; chunks a, chunks b
 * WHERE a.id = 7). x is the same for every row of one run, so it is
 * evaluated once and its value stands in the call until the run ends: what
 * finds nearest rows (vecscan.c, jointopk.c) sees a constant. */
#include "btree.h"
#include "codec.h"
#include "exec_int.h"
#include "functions.h"
#include "select_int.h"

#include <string.h>

typedef struct Pinning {
    EvalCtx *ctx;
    const SourceList *sl;
    const Select *s;
    Pins *pins;
} Pinning;

/* Source m adds no rows of NULLs to the result. */
static bool inner(const Pinning *p, int m) {
    if (p->s->from[m].lateral) return false;
    for (int k = 0; k < p->s->nfrom; k++) {
        const JoinKind how = p->s->from[k].join;
        if (how == JOIN_RIGHT || how == JOIN_FULL || (k == m && how == JOIN_LEFT)) return false;
    }
    return true;
}

/* The rowid that w fixes for source m, a constant. */
static bool fixed_rowid(const Pinning *p, int m, const Expr *w, int64_t *id) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return fixed_rowid(p, m, w->a, id) || fixed_rowid(p, m, w->b, id);
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    const Table *t = p->sl->src[m].t;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *k = side ? w->a : w->b;
        const int col = access_level_col(p->sl, m, c);
        Value v;
        if (!k->konst || (col != t->ncols && (col < 0 || col != t->ipk))) continue;
        if (!eval_quiet(p->ctx, k, &v) || v.type != VT_INT) return false;
        *id = v.u.i;
        return true;
    }
    return false;
}

/* … WHERE or the ON of an inner join. */
static bool fixed_id(const Pinning *p, int m, int64_t *id) {
    if (fixed_rowid(p, m, p->s->where, id)) return true;
    for (int k = 1; k < p->s->nfrom; k++) {
        if (p->s->from[k].join != JOIN_LEFT && fixed_rowid(p, m, p->s->from[k].on, id)) return true;
    }
    return false;
}

/* One value of a table that is still in the file (cold.h). */
typedef struct FileValue {
    Arena *a;
    int col;
    Value v;
} FileValue;

static bool on_value(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)rowid;
    FileValue *f = ud;
    Dec dec = {data, data + len, true};
    for (int c = 0; c < f->col && dec.p < dec.end; c++) dec_skip(&dec);
    if (dec.p < dec.end) f->v = dec_value(&dec, f->a);
    if (!dec.ok) f->v = v_null();
    return true;
}

static bool file_value(const Pinning *p, int m, int col, Value *v) {
    const Table *t = p->sl->src[m].t->origin;
    int64_t id;
    if (t->fts || !inner(p, m) || !fixed_id(p, m, &id)) return false;
    FileValue f = {p->ctx->arena, col, v_null()};
    if (!bt_get(((Db *)p->ctx->db)->pager, t->root, id, on_value, &f)) return false;
    *v = f.v;
    return v->type != VT_NULL;
}

/* The only row source m can have in the result, or NULL: not known. */
static const Row *only_row(const Pinning *p, int m) {
    const Table *t = p->sl->src[m].t;
    if (t->origin || t->stream || t->gen || t->unsorted || !inner(p, m)) return NULL;
    if (t->rows.len == 1) return t->rows.items[0];
    int64_t id;
    if (!t->rows.len || t->auto_index || !fixed_id(p, m, &id)) return NULL;
    size_t lo = 0, hi = t->rows.len;
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2;
        if (t->rows.items[mid]->rowid < id) lo = mid + 1;
        else hi = mid;
    }
    return lo < t->rows.len && t->rows.items[lo]->rowid == id ? t->rows.items[lo] : NULL;
}

/* A copy of x whose value depends on no row (NULL: it may): columns of
 * one-row sources replaced by their values, other parts as they are. */
static Expr *steady(const Pinning *p, Expr *x) {
    Arena *a = p->ctx->arena;
    if (x->konst) return x;
    switch (x->kind) {
    case EX_COLUMN: {
        if (x->depth > 0) return x;
        for (int m = 0; m < p->sl->n; m++) {
            const int col = access_level_col(p->sl, m, x);
            if (col < 0) continue;
            const Table *t = p->sl->src[m].t;
            const Row *r = only_row(p, m);
            Value v;
            if (r) v = col < t->ncols ? r->vals[col] : v_int(r->rowid);
            else if (!t->origin || t->origin->part || col >= t->ncols || !file_value(p, m, col, &v)) return NULL;
            Expr *lit = arena_alloc(a, sizeof *lit);
            lit->kind = EX_LITERAL;
            lit->off = x->off;
            lit->end = x->end;
            lit->konst = true;
            lit->bound = true;
            lit->lit = v;
            return lit;
        }
        return NULL;
    }
    case EX_SUBQUERY:
        if (x->rown || !check_unrun(p->ctx, x) || !x->sub->ran || x->sub->correlated || x->sub->no_memo) return NULL;
        return x;
    case EX_CAST: case EX_UNARY: break;
    case EX_FUNC:
        if (x->win || x->agg || !x->fdef || x->fdef->nondet) return NULL;
        break;
    default: return NULL;
    }
    Expr *c = arena_alloc(a, sizeof *c);
    *c = *x;
    c->cache = NULL;
    if (x->a && !(c->a = steady(p, x->a))) return NULL;
    if (x->nargs) c->args = arena_alloc(a, sizeof(Expr *) * (size_t)x->nargs);
    for (int i = 0; i < x->nargs; i++) {
        if (!(c->args[i] = steady(p, x->args[i]))) return NULL;
    }
    return c;
}

static void pin_call(const Pinning *p, Expr *e) {
    for (int side = 0; side < 2; side++) {
        const Expr *c = e->args[side];
        Expr *x = e->args[1 - side];
        if (c->kind != EX_COLUMN || c->depth || x->konst) continue;
        const int src = access_src_of_col(p->sl, c->col);
        if (p->sl->n == 1 ? c->col < 0 : src < 0) continue;
        const Table *t = p->sl->src[p->sl->n == 1 ? 0 : src].t;
        const int col = p->sl->n == 1 ? c->col : access_level_col(p->sl, src, c);
        if (col < 0 || col >= t->ncols || (t->cols[col].vec_dims <= 0 && !t->auto_index)) continue;
        if (t->rows.len < ROWS_FROM(64) && !t->origin) continue; /* (nothing to be saved) */
        const Expr *y = steady(p, x);
        Value v;
        if (!y || !eval_quiet(p->ctx, y, &v) || (v.type != VT_VECTOR && v.type != VT_TEXT)) continue;
        Expr *lit = arena_alloc(p->ctx->arena, sizeof *lit);
        lit->kind = EX_LITERAL;
        lit->off = x->off;
        lit->end = x->end;
        lit->konst = lit->bound = true;
        lit->lit = v;
        vec_push(p->pins, ((Pin){&e->args[1 - side], x}));
        e->args[1 - side] = lit;
        return;
    }
}

static void pin_in(const Pinning *p, Expr *e) {
    if (!e || e->konst) return;
    if (e->kind == EX_FUNC && e->nargs == 2 && e->fdef && strncmp(e->fdef->name, "vec_distance_", 13) == 0) {
        pin_call(p, e);
        return;
    }
    pin_in(p, e->a);
    pin_in(p, e->b);
    pin_in(p, e->c);
    for (int i = 0; i < e->nargs; i++) pin_in(p, e->args[i]);
    if (!e->win) return;
    for (int i = 0; i < e->win->npart; i++) pin_in(p, e->win->part[i]);
    for (int i = 0; i < e->win->norder; i++) pin_in(p, e->win->order[i].e);
}

/* … a distance to something else than a constant. (Whether the query is
 * correlated is not known before its first run.) */
static bool has_distance(const Expr *e) {
    if (!e || e->konst) return false;
    if (e->kind == EX_FUNC && e->nargs == 2 && e->fdef && strncmp(e->fdef->name, "vec_distance_", 13) == 0) return !e->args[0]->konst && !e->args[1]->konst;
    if (has_distance(e->a) || has_distance(e->b) || has_distance(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_distance(e->args[i])) return true;
    }
    for (int i = 0; e->win && i < e->win->npart; i++) {
        if (has_distance(e->win->part[i])) return true;
    }
    for (int i = 0; e->win && i < e->win->norder; i++) {
        if (has_distance(e->win->order[i].e)) return true;
    }
    return false;
}

bool may_pin(const Select *s, const SourceList *sl, const ResultCol *rcs, int ncols) {
    if (!sl->n) return false;
    bool any = has_distance(s->where) || has_distance(s->having);
    for (int i = 0; i < ncols && !any; i++) any = has_distance(rcs[i].e);
    for (int i = 0; i < s->norder && !any; i++) any = has_distance(s->order[i].e);
    return any;
}

void pin_vectors(EvalCtx *ctx, const SourceList *sl, const Select *s, const ResultCol *rcs, int ncols, Pins *pins) {
    if (((const Db *)ctx->db)->dry || !sl->n) return;
    const Pinning p = {ctx, sl, s, pins};
    for (int i = 0; i < ncols; i++) pin_in(&p, rcs[i].e);
    pin_in(&p, s->where);
    pin_in(&p, s->having);
    for (int i = 0; i < s->norder; i++) pin_in(&p, s->order[i].e);
}

void unpin_vectors(Pins *pins) {
    for (size_t i = pins->len; i-- > 0;) *pins->items[i].at = pins->items[i].was;
    vec_free(pins);
}
