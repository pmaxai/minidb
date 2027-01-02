/* Indexes on expressions for the planner of loops (joincost.c): an expression
 * that such an index of a table has as an item is taken for a column more of
 * the table, with a number of its own behind the rowid's. The rows in such an
 * index's order are those of its value table (xvals.h). */
#include "joincost_int.h"
#include "labels.h"
#include "xvals.h"

#include <string.h>

enum { ITEMS = 32 /* numbers for an index's items */ };

static const XPath *paths(const Scan *sc, int s, int *n) {
    Table *t = sc->sl->src[s].t;
    *n = 0;
    return t->xindexes.len ? xpaths_of(sc->ctx->db, t, n) : NULL;
}

/* The number of the first item that is e, or -1. */
static int number_of(const Table *t, const XPath *x, int n, const Expr *e, int base) {
    for (int i = 0; i < n; i++) {
        for (int j = 0; x[i].x && j < x[i].n && j < ITEMS; j++) {
            if (x[i].e[j]->kind != EX_COLUMN && xpath_same(e, x[i].e[j], base)) return t->ncols + 1 + i * ITEMS + j;
        }
    }
    return -1;
}

int jc_item(const Scan *sc, int s, const Expr *e) {
    int n;
    const XPath *x = e->konst || e->kind == EX_LITERAL ? NULL : paths(sc, s, &n);
    return x ? number_of(sc->sl->src[s].t, x, n, e, sc->sl->src[s].base) : -1;
}

const TableKey *jc_item_key(const Plan *p, int s, const XPath *x, int n, int i) {
    const Table *t = p->sc->sl->src[s].t;
    Arena *a = p->sc->ctx->arena;
    const XPath *of = &x[i];
    if (of->n > ITEMS) return NULL;
    TableKey *k = arena_alloc(a, sizeof *k);
    *k = (TableKey){.n = of->n, .name = of->x->name, .seq = of->seq, .path = of, .desc = of->desc, .cols = arena_alloc(a, sizeof(int) * (size_t)of->n), .colls = arena_alloc(a, sizeof(int) * (size_t)of->n)};
    for (int j = 0; j < of->n; j++) {
        k->cols[j] = of->e[j]->kind == EX_COLUMN ? (of->e[j]->col < 0 ? t->ncols : of->e[j]->col) : number_of(t, x, n, of->e[j], 0);
        k->colls[j] = of->coll ? of->coll[j] : 0;
        if (k->cols[j] < 0) return NULL;
    }
    return k;
}

/* Are all columns in e the index's, or in expressions that are items of it?
 * (bare: SQLite reads such an expression's columns, beside windows, where only
 * what those are of is computed at once) */
static bool has_all(const Table *t, const XPath *x, const Expr *e, int base, bool bare) {
    if (!e || e->konst) return true;
    if (e->sub && (!e->sub->ran || e->sub->no_memo)) return false;
    for (int i = 0; e->sub && i < e->sub->nouter; i++) { /* (what it reads of this query) */
        if (!has_all(t, x, e->sub->outer[i], base, bare)) return false;
    }
    for (int j = 0; j < x->n && !e->sub && !e->win && !(bare && e->kind != EX_COLUMN); j++) {
        if (xpath_same(e, x->e[j], base)) return true;
    }
    if (e->kind == EX_COLUMN) return e->depth || e->col < base || e->col - base == t->ipk || e->col - base >= t->ncols || labels_hold(t, e->col - base);
    bare = bare && !e->win;
    if (!has_all(t, x, e->a, base, bare) || !has_all(t, x, e->b, base, bare) || !has_all(t, x, e->c, base, bare)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!has_all(t, x, e->args[i], base, bare)) return false;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (!has_all(t, x, e->agg_order[i].e, base, bare)) return false;
    }
    for (int i = 0; e->win && i < e->win->npart; i++) {
        if (!has_all(t, x, e->win->part[i], base, false)) return false;
    }
    for (int i = 0; e->win && i < e->win->norder; i++) {
        if (!has_all(t, x, e->win->order[i].e, base, false)) return false;
    }
    return true;
}

/* Is condition w one of those of a partial index (joined by AND)? */
static bool among(const Expr *w, const Expr *condition, int base) {
    if (condition && condition->kind == EX_BINARY && condition->op == OP_AND) return among(w, condition->a, base) || among(w, condition->b, base);
    return condition && xpath_same(w, condition, base);
}

/* … in the conditions w but for those that a partial index has itself, which SQLite drops? */
static bool where_has_all(const Table *t, const XPath *x, const Expr *w, int base) {
    if (w && w->kind == EX_BINARY && w->op == OP_AND) return where_has_all(t, x, w->a, base) && where_has_all(t, x, w->b, base);
    return has_all(t, x, w, base, false) || among(w, x->where, base);
}

static Expr *binary(Arena *a, OpKind op, Expr *l, Expr *r) {
    return memcpy(arena_alloc(a, sizeof *l), &(Expr){.kind = EX_BINARY, .op = op, .a = l, .b = r, .off = l->off, .end = r->end}, sizeof *l);
}

const Expr *jc_own_where(const Plan *p, int s) {
    if (p->n == 1) return p->where;
    Arena *a = p->sc->ctx->arena;
    const Source *src = &p->sc->sl->src[s];
    Expr *all = NULL, *null = arena_alloc(a, sizeof *null);
    *null = (Expr){.kind = EX_LITERAL, .konst = true};
    for (int i = 0; i < p->nt; i++) {
        const Term *x = &p->t[i];
        if (x->derived || x->of || x->w->konst || (p->sc->fills[s] ? x->outer != s : x->outer) || !(x->reads >> s & 1)) continue;
        if (access_local_to(p->sc->sl, s, x->w)) {
            Expr *w = access_rebased(a, x->w, src);
            all = all ? binary(a, OP_AND, all, w) : w;
            continue;
        }
        for (int c = 0; c < src->t->ncols; c++) { /* (what a condition with other tables' columns says of this one: not NULL) */
            Expr *k = arena_alloc(a, sizeof *k);
            *k = (Expr){.kind = EX_COLUMN, .col = src->base + c, .aff = src->t->cols[c].aff, .coll = src->t->cols[c].coll};
            if (!ix_needs(a, x->w, k)) continue;
            k->col = c;
            Expr *w = binary(a, OP_ISNOT, k, null);
            w->coll = k->coll;
            all = all ? binary(a, OP_AND, all, w) : w;
        }
    }
    return all;
}

static bool item_covers(const Plan *p, int src, const XPath *x) {
    const Select *q = p->sc->ctx->sel;
    const Source *s = &p->sc->sl->src[src];
    if (!q || q->from != p->sc->items || !q->nres || p->nt == TERMS) return false;
    bool windows = false;
    for (int i = 0; i < q->nres && !q->ngroup; i++) windows = windows || has_window(q->res[i]);
    if (p->n == 1 && !where_has_all(s->t, x, p->side ? q->where : p->where, s->base)) return false;
    for (int i = 0; i < p->nt && p->n > 1; i++) {
        if (!p->t[i].derived && !p->t[i].of && !where_has_all(s->t, x, p->t[i].w, s->base)) return false;
    }
    if (!has_all(s->t, x, q->having, s->base, false)) return false;
    for (int i = 0; i < q->nres; i++) {
        if (!has_all(s->t, x, q->res[i], s->base, windows)) return false;
    }
    for (int i = 0; i < q->ngroup; i++) {
        if (!has_all(s->t, x, q->group[i], s->base, false)) return false;
    }
    for (int i = 0; i < q->norder; i++) {
        if (!(q->order_ref && q->order_ref[i] >= 0) && !has_all(s->t, x, q->order[i].e, s->base, windows)) return false;
    }
    return true;
}

bool jc_item_covers(const Plan *p, int src, const XPath *x, bool *by_item) {
    *by_item = false;
    if (!item_covers(p, src, x)) return false;
    XPath columns = *x; /* (without its expressions) */
    columns.n = 0;
    columns.e = arena_alloc(p->sc->ctx->arena, sizeof *columns.e * (size_t)(x->n + 1));
    for (int j = 0; j < x->n; j++) {
        if (x->e[j]->kind == EX_COLUMN) columns.e[columns.n++] = x->e[j];
    }
    *by_item = columns.n < x->n && !item_covers(p, src, &columns);
    return true;
}

const TableKey *jc_item_values(const Scan *sc, int s, Arena *a, const TableKey *k) {
    if (!k || !k->path) return k;
    const size_t n = (size_t)k->n;
    TableKey *own = arena_alloc(a, sizeof *own), *over = arena_alloc(a, sizeof *over);
    *own = *k;
    own->cols = memcpy(arena_alloc(a, sizeof(int) * n), k->cols, sizeof(int) * n);
    own->colls = memcpy(arena_alloc(a, sizeof(int) * n), k->colls, sizeof(int) * n);
    Table *t = sc->sl->src[s].t;
    const bool large = t->rows.len > 4096; /* (it is not read in SQLite's order, only the groups come so) */
    if (!large) own->values = xvals_table(sc->ctx->db, t, k->path);
    *over = (TableKey){.n = k->n, .desc = k->desc, .cols = arena_alloc(a, sizeof(int) * n)};
    for (int j = 0; j < k->n; j++) over->cols[j] = xpath_col(k->path, j);
    own->over = over;
    return own->values || large ? own : NULL;
}
