/* Copies of statements as parsed, for triggers (trigger.h): the executor
 * writes into the tree it runs (binding, folding, caches), and a trigger's
 * statements run once per row, each time with that row's values in place
 * of NEW.column and OLD.column. */
#include "ast_copy.h"

#include <string.h>

#include "exec_int.h"
#include "textutil.h"

typedef struct Copy {
    Arena *a;
    const TrigRow *nw, *old; /* NULL: the names stay */
} Copy;

static bool same(const char *x, const char *y) { return ascii_casecmp_n(x, strlen(x), y, strlen(y)) == 0; }

/* The value of a column (or the rowid by one of its names), or NULL. */
static const Value *row_value(const TrigRow *r, const char *name, int *coll) {
    *coll = 0;
    for (int i = 0; i < r->n; i++) {
        if (!same(r->names[i], name)) continue;
        *coll = r->colls[i];
        return &r->vals[i];
    }
    return r->has_rowid && (same(name, "rowid") || same(name, "_rowid_") || same(name, "oid")) ? &r->rowid : NULL;
}

static Select *sel(const Copy *c, const Select *s);
static Expr *ex(const Copy *c, const Expr *e);

static Expr **exprs(const Copy *c, Expr *const *e, int n) {
    if (!e) return NULL;
    Expr **o = arena_alloc_raw(c->a, sizeof(Expr *) * ((size_t)n + 1));
    for (int i = 0; i < n; i++) o[i] = ex(c, e[i]);
    o[n] = NULL;
    return o;
}

static void *copy_of(const Copy *c, const void *p, size_t size) {
    void *o = arena_alloc_raw(c->a, size + 1);
    memcpy(o, p, size);
    return o;
}

static OrderTerm *terms(const Copy *c, const OrderTerm *t, int n) {
    if (!t) return NULL;
    OrderTerm *o = copy_of(c, t, sizeof *o * (size_t)n);
    for (int i = 0; i < n; i++) o[i].e = ex(c, t[i].e);
    return o;
}

static WindowSpec *window(const Copy *c, const WindowSpec *w) {
    if (!w) return NULL;
    WindowSpec *o = copy_of(c, w, sizeof *o);
    o->part = exprs(c, w->part, w->npart);
    o->order = terms(c, w->order, w->norder);
    o->fstart_n = ex(c, w->fstart_n);
    o->fend_n = ex(c, w->fend_n);
    return o;
}

static Expr *ex(const Copy *c, const Expr *e) {
    if (!e) return NULL;
    Expr *o = arena_alloc_raw(c->a, sizeof *o);
    if (e->kind == EX_COLUMN && e->table && (c->nw || c->old)) {
        const TrigRow *r = c->nw && same(e->table, "new") ? c->nw : c->old && same(e->table, "old") ? c->old : NULL;
        int coll;
        const Value *v = r ? row_value(r, e->name, &coll) : NULL;
        if (v) {
            if (name_probe && name_probe->rows && v != &r->rowid && v - r->vals == name_probe->col) vec_push(&name_probe->places, e->off);
            *o = (Expr){.kind = EX_LITERAL, .off = e->off, .end = e->end, .lit = *v, .bound = true, .of_row = true,
                        .of_rowid = v == &r->rowid || v - r->vals == r->ipk, .coll = coll, .height = e->height};
            return o;
        }
    }
    *o = *e;
    o->a = ex(c, e->a);
    o->b = ex(c, e->b);
    o->c = ex(c, e->c);
    o->args = exprs(c, e->args, e->nargs);
    o->agg_order = terms(c, e->agg_order, e->nagg_order);
    o->sub = sel(c, e->sub);
    o->win = window(c, e->win);
    if (e->in) o->in = arena_alloc(c->a, sizeof *o->in);
    return o;
}

static ResultCol *results(const Copy *c, const ResultCol *r, int n) {
    if (!r) return NULL;
    ResultCol *o = copy_of(c, r, sizeof *o * (size_t)n);
    for (int i = 0; i < n; i++) o[i].e = ex(c, r[i].e);
    return o;
}

static Cte *with(const Copy *c, const Cte *w, int n) {
    if (!w) return NULL;
    Cte *o = copy_of(c, w, sizeof *o * (size_t)n);
    for (int i = 0; i < n; i++) o[i].sel = sel(c, w[i].sel);
    return o;
}

static FromItem *from(const Copy *c, const FromItem *f, int n) {
    if (!f) return NULL;
    FromItem *o = copy_of(c, f, sizeof *o * (size_t)n);
    for (int i = 0; i < n; i++) {
        o[i].args = exprs(c, f[i].args, f[i].nargs);
        o[i].sub = sel(c, f[i].sub);
        o[i].on = ex(c, f[i].on);
    }
    return o;
}

/* (cores of a compound: one after the other) */
static Select *sel(const Copy *c, const Select *s) {
    Select *first = NULL, **at = &first;
    for (; s; s = s->next) {
        Select *o = copy_of(c, s, sizeof *o);
        o->cols = results(c, s->cols, s->ncols);
        o->again = NULL;
        o->order = terms(c, s->order, s->norder);
        o->from = from(c, s->from, s->nfrom);
        o->where = ex(c, s->where);
        o->group = exprs(c, s->group, s->ngroup);
        o->having = ex(c, s->having);
        if (s->nwin) {
            o->win_specs = copy_of(c, s->win_specs, sizeof *o->win_specs * (size_t)s->nwin);
            for (int i = 0; i < s->nwin; i++) o->win_specs[i] = window(c, s->win_specs[i]);
        }
        o->limit = ex(c, s->limit);
        o->offset = ex(c, s->offset);
        if (s->values) {
            o->values = arena_alloc_raw(c->a, sizeof *o->values * ((size_t)s->nvalues + 1));
            for (int i = 0; i < s->nvalues; i++) o->values[i] = exprs(c, s->values[i], s->values_len);
        }
        o->ctes = with(c, s->ctes, s->nctes);
        o->compound = sel(c, s->compound);
        *at = o;
        at = &o->next;
    }
    return first;
}

static Insert *insert(const Copy *c, const Insert *s) {
    Insert *o = copy_of(c, s, sizeof *o);
    if (s->rows) {
        o->rows = arena_alloc_raw(c->a, sizeof *o->rows * ((size_t)s->nrows + 1));
        for (int r = 0; r < s->nrows; r++) o->rows[r] = exprs(c, s->rows[r], s->row_len);
    }
    if (s->ups) {
        o->ups = copy_of(c, s->ups, sizeof *o->ups * (size_t)s->nups);
        for (int i = 0; i < s->nups; i++) {
            o->ups[i].exprs = exprs(c, s->ups[i].exprs, s->ups[i].n);
            o->ups[i].where = ex(c, s->ups[i].where);
        }
    }
    o->select = sel(c, s->select);
    return o;
}

static Update *update(const Copy *c, const Update *s) {
    Update *o = copy_of(c, s, sizeof *o);
    o->exprs = exprs(c, s->exprs, s->n);
    o->where = ex(c, s->where);
    o->from = sel(c, s->from);
    return o;
}

Expr *ast_copy_expr(Arena *a, const Expr *e, const TrigRow *nw, const TrigRow *old) { return ex(&(Copy){a, nw, old}, e); }

Update *ast_copy_update(Arena *a, const Update *u) { return update(&(Copy){a, NULL, NULL}, u); }

Insert *ast_copy_insert(Arena *a, const Insert *s) { return insert(&(Copy){a, NULL, NULL}, s); }

Cte *ast_copy_with(Arena *a, Cte *const *w, int n) {
    Cte *o = arena_alloc(a, sizeof *o * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        o[i] = *w[i];
        o[i].sel = sel(&(Copy){a, NULL, NULL}, w[i]->sel);
        o[i].table = o[i].working = NULL;
        o[i].busy = false;
    }
    return o;
}

Stmt *ast_copy(Arena *a, const Stmt *st, const TrigRow *nw, const TrigRow *old) {
    const Copy c = {a, nw, old};
    Stmt *o = copy_of(&c, st, sizeof *o);
    o->ctes = with(&c, st->ctes, st->nctes);
    if (st->insert) o->insert = insert(&c, st->insert);
    if (st->update) o->update = update(&c, st->update);
    if (st->select) o->select = sel(&c, st->select);
    if (st->del) {
        o->del = copy_of(&c, st->del, sizeof *o->del);
        o->del->where = ex(&c, st->del->where);
    }
    return o;
}
