/* FROM subqueries, WITH tables and views folded into the query that reads
 * them, instead of storing their rows first: SELECT … FROM (SELECT a, b * 2
 * AS c FROM t WHERE a > 5) x WHERE x.c = 4 reads t with both conditions, so
 * indexes, column copies and top-k searches of t serve it (SQLite's query
 * flattener). Done once per query, on the syntax tree, before its tables
 * open: the subquery's tables take its place in FROM (FromItem.flat), its
 * WHERE joins the query's (or the ON of a LEFT JOIN), and binding puts its
 * result expressions where its columns are named (Source.flat).
 *
 * Folded is a query of joined tables without anything that needs all its
 * rows (DISTINCT, GROUP BY, LIMIT, windows, a compound) and whose names
 * all resolve; everything else is left as it is, errors included. All in
 * the statement arena. */
#include "aggregate.h"
#include "fold_int.h"
#include "functions.h"
#include "jsonhas.h"
#include "parser.h"
#include "astwalk.h"
#include "select_int.h"

#include <stdio.h>
#include <string.h>



/* A folded query: its tables (their ONs and all expressions name columns by
 * the table's number there: Expr.star) and what it shows. */
typedef struct Folded {
    FromItem *items;
    int nitems;
    Expr *where;
    const char **names;
    Expr **cols;
    int ncols;
    OrderTerm *order;
    int norder;
} Folded;

/* What a name in one query's FROM reaches. */
typedef struct Reach {
    const char *name;    /* NULL: nothing by `name.` */
    const Table *t;      /* a table, number at, or … */
    int at;
    const Folded *sub;   /* … a folded query */
    bool *hidden;        /* JOIN … USING: columns that a table before has, too: only `name.` reaches them (or NULL) */
} Reach;

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* ---- expressions ---- */

typedef struct Taking {
    Fold *f;
    const Reach *r; /* names are looked up here (NULL: the expression has none left) */
    int nr;
    bool subs;      /* subqueries may come along */
    const Select *q; /* the query it stands in, whose names for its results come before those outside (NULL: none) */
    size_t scope;   /* … with so many WITH tables in sight */
} Taking;

static Expr *take(const Taking *t, const Expr *e, int height);

/* Can its value be the text of a JSON function? */
static bool gives_json(const Expr *e) {
    if (!e) return false;
    if ((e->kind == EX_BINARY && e->op == OP_PTR) || (e->kind == EX_FUNC && strlen(e->name) > 4 && ascii_casecmp_n(e->name, 4, "json", 4) == 0) ||
        (e->kind == EX_FUNC && same(e->name, "json"))) return true;
    if (e->kind == EX_SUBQUERY && e->sub->ncols && gives_json(e->sub->cols[0].e)) return true;
    if (gives_json(e->a) || gives_json(e->b) || gives_json(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (gives_json(e->args[i])) return true;
    }
    return false;
}

const Expr *fold_collate(const Expr *e) {
    if (!e || e->sub || e->as_col) return NULL;
    if (e->kind == EX_COLLATE) return e;
    const Expr *c = fold_collate(e->a);
    if (!c) c = fold_collate(e->b);
    if (!c) c = fold_collate(e->c);
    for (int i = 0; i < e->nargs && !c; i++) c = fold_collate(e->args[i]);
    return c;
}

Expr *fold_as_column(Arena *a, Expr *e) {
    if (!e || e->kind == EX_COLUMN) return e;
    const Expr *by = e->kind == EX_COLLATE ? NULL : fold_collate(e);
    if (by) {
        Expr *c = arena_alloc(a, sizeof *c);
        *c = (Expr){.kind = EX_COLLATE, .off = e->off, .end = e->end, .a = e, .coll = by->coll};
        e = c;
    }
    e->as_col = true;
    return e;
}

/* e, a folded subquery's column that `as` names, as it is there: a function
 * that puts JSON together sees a text, whatever made it. */
static Expr *as_column(Arena *a, const Expr *as, Expr *e) {
    if (!e || !as->json_arg || !gives_json(e)) return e;
    Expr *plain = arena_alloc(a, sizeof *plain);
    plain->kind = EX_UNARY;
    plain->op = OP_PLAIN;
    plain->a = e;
    return plain;
}

/* The column of r that a name reaches, or -1. */
static int reach_column(const Reach *r, const char *name) {
    if (r->t) return table_find_column(r->t, name);
    for (int c = 0; c < r->sub->ncols; c++) {
        if (same(r->sub->names[c], name)) return c;
    }
    return -1;
}

/* e names nothing in its query: a column of one around that which it is
 * folded into? */
static Expr *outer_column(const Taking *t, const Expr *e) {
    int depth, k, c;
    Expr *x = arena_alloc(t->f->a, sizeof *x);
    *x = *e;
    for (int i = 0; t->q && i < t->q->ncols && !e->table; i++) {
        if (t->q->cols[i].alias && same(t->q->cols[i].alias, e->name)) return NULL;
    }
    if (!t->q || !t->f->outer || !bind_find_outer(t->f->outer, x, &depth, &k, &c)) return NULL;
    const EvalCtx *o = t->f->outer;
    for (int d = 1; d < depth; d++) o = o->parent;
    const SourceList *sl = o->scope;
    const Source *s = &sl->src[k];
    if (s->flat) {
        x = flat_column(s->flat, c, e, e->off, e->end, depth);
        fold_outwards(x, depth);
        return x;
    }
    if (c >= 0 && s->using_k && s->using_k[c]) return NULL;
    *x = (Expr){.kind = EX_COLUMN, .off = e->off, .end = e->end, .name = e->name, .table = e->table, .star = c >= 0 ? c + 1 : -1, .star_src = k, .star_depth = depth, .star_out = depth};
    return x;
}

static Expr *take_column(const Taking *t, const Expr *e, int height) {
    const Reach *hit = NULL;
    int col = -1;
    for (int i = 0; i < t->nr; i++) {
        const Reach *r = &t->r[i];
        if (e->table && (!r->name || !same(r->name, e->table))) continue;
        const int c = reach_column(r, e->name);
        if (c < 0 || (!e->table && r->hidden && r->hidden[c])) continue;
        if (hit) return NULL; /* ambiguous */
        hit = r;
        col = c;
    }
    if (!hit && is_rowid_name(e->name)) {
        for (int i = 0; i < t->nr; i++) {
            if (e->table ? !t->r[i].name || !same(t->r[i].name, e->table) : t->nr > 1) continue;
            if (hit || !t->r[i].t || !names_rowid(t->r[i].t, e->name)) return NULL;
            hit = &t->r[i];
        }
    }
    if (!hit) return outer_column(t, e);
    if (hit->sub) {
        const Taking all = {t->f, NULL, 0, true, NULL, 0};
        return fold_as_column(t->f->a, as_column(t->f->a, e, take(&all, hit->sub->cols[col], height)));
    }
    Expr *c = arena_alloc(t->f->a, sizeof *c);
    c->kind = EX_COLUMN;
    c->off = e->off;
    c->end = e->end;
    c->name = col >= 0 ? hit->t->cols[col].name : hit->t->ipk >= 0 ? hit->t->cols[hit->t->ipk].name : "rowid"; /* (as SQLite names it) */
    c->star = col >= 0 ? col + 1 : -1;
    c->star_src = hit->at;
    return c;
}

static Expr *sub_column(void *ud, const Expr *e) { return e->star ? NULL : take_column(ud, e, 0); }

/* e with a subquery that reads stored tables (fold_sub.c). */
static Expr *take_sub(const Taking *t, const Expr *e, int height) {
    if (!t->subs) return NULL;
    Expr *left = e->a ? take(t, e->a, height + 1) : NULL;
    if (e->a && !left) return NULL;
    Expr *c = fold_take_sub(&(SubTaking){t->f->db, t->f->a, t->scope, &t->f->nodes, t->r ? sub_column : NULL, (void *)t, false, false}, e);
    if (c) c->a = left;
    return c;
}

/* A copy of e with its names resolved, or NULL: something in it cannot be
 * moved (a subquery of a subquery, an aggregate, a function that differs from call to
 * call or costs too much to run for each place it is named). */
static Expr *take(const Taking *t, const Expr *e, int height) {
    if (height > HEIGHT || ++t->f->nodes > NODES) return NULL;
    if (e->win || e->nagg_order || e->rown || e->subcol) return NULL;
    if (e->sub) return take_sub(t, e, height);
    switch (e->kind) {
    case EX_COLUMN:
        if (t->r && !e->star) return take_column(t, e, height);
        if (t->r && (!e->star_depth || !t->subs)) return NULL; /* (else a column of a query around both) */
        break;
    case EX_LITERAL: case EX_UNARY: case EX_BINARY: case EX_IN: case EX_BETWEEN: case EX_LIKE: case EX_CASE: case EX_CAST: case EX_COLLATE: break;
    case EX_FUNC: {
        DbError scratch = {0};
        if (e->star_arg || e->distinct || e->agg_filter || aggregate_kind(e) != AGG_NONE) return NULL;
        const FuncDef *d = check_function(e, &scratch);
        if (!d || d->nondet || same(e->name, "embed")) return NULL;
        break;
    }
    default: return NULL;
    }
    Expr *c = arena_alloc_raw(t->f->a, sizeof *c);
    *c = *e;
    c->cache = NULL;
    c->konst = false;
    if (e->in) c->in = arena_alloc(t->f->a, sizeof *c->in);
    const Expr *kid[3] = {e->a, e->b, e->c};
    Expr **to[3] = {&c->a, &c->b, &c->c};
    for (int i = 0; i < 3; i++) {
        if (kid[i] && !(*to[i] = take(t, kid[i], height + 1))) return NULL;
    }
    if (e->nargs) c->args = arena_alloc_raw(t->f->a, sizeof(Expr *) * (size_t)e->nargs);
    for (int i = 0; i < e->nargs; i++) {
        if (!(c->args[i] = take(t, e->args[i], height + 1))) return NULL;
    }
    return c;
}

Expr *fold_copy(Db *db, Arena *a, const Expr *e, bool columns) {
    Fold one = {.db = db, .a = a};
    static const Reach none;
    const Taking t = {&one, columns ? NULL : &none, 0, false, NULL, 0};
    return take(&t, e, 0);
}

/* The tables q names get numbers that much higher. */
static void shift_all(Folded *q, int by) {
    fold_shift(q->where, by);
    for (int i = 0; i < q->nitems; i++) fold_shift(q->items[i].on, by);
    for (int i = 0; i < q->ncols; i++) fold_shift(q->cols[i], by);
    for (int i = 0; i < q->norder; i++) fold_shift(q->order[i].e, by);
}

/* e, 1 or -1 say, stands in ORDER BY or GROUP BY as a value, not as the
 * number of a column (term_number). */
void fold_no_number(Expr *e) {
    while (e->kind == EX_UNARY && e->a) e = e->a;
    if (e->kind == EX_LITERAL) e->bound = true;
}

Expr *flat_column(const Flat *f, int c, const Expr *as, uint32_t off, uint32_t end, int depth) {
    Fold one = {.a = f->a};
    const Taking all = {&one, NULL, 0, true, NULL, 0};
    Expr *e;
    if (!depth && f->shared[c]) { /* (a subquery in it runs once for all places in a row of the query) */
        e = arena_alloc(f->a, sizeof *e);
        *e = *f->shared[c];
    } else {
        e = take(&all, f->cols[c], 0);
        fold_placed(e, off, end, depth); /* (errors point at the name; the subquery may be another text: a view's) */
        if (!depth && fold_has_sub(e)) {
            f->shared[c] = arena_alloc(f->a, sizeof *e);
            *f->shared[c] = *e;
        }
    }
    if (as) e = as_column(f->a, as, e);
    e = fold_as_column(f->a, e);
    e->as = f->names[c];
    fold_no_number(e);
    return e;
}

static Expr *both(Arena *a, Expr *l, Expr *r) {
    if (!l || !r) return l ? l : r;
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = EX_BINARY;
    e->op = OP_AND;
    e->a = l;
    e->b = r;
    e->off = l->off;
    e->end = r->end;
    return e;
}

/* ---- queries ---- */

bool fold_named(Fold *f, const FromItem *it, size_t scope, Named *n) {
    memset(n, 0, sizeof *n);
    n->scope = scope;
    if (it->is_func || it->join == JOIN_RIGHT || it->join == JOIN_FULL) return false;
    if (it->sub) {
        n->q = it->sub;
        n->cols = it->names ? it->names->cols : NULL;
        n->ncols = it->names ? it->names->ncols : 0;
        return true;
    }
    for (size_t i = it->schema || it->real ? 0 : scope; i-- > 0;) {
        const Cte *c = f->db->ctes.items[i];
        if (!same(c->name, it->name)) continue;
        if (cte_is_recursive(c)) return false;
        if (c->stored || c->busy || c->working || (c->sel->ran && cte_correlated(c))) return false; /* (ran: its names of queries outside are resolved, as seen from where it stands) */
        n->q = c->sel;
        n->scope = c->scope;
        n->cols = c->cols;
        n->ncols = c->cols ? c->ncols : 0;
        return true;
    }
    const Table *t = catalog_find(&f->db->catalog, it->name);
    if (!t || t->fts || it->schema || (it->stored && t->temp)) return false;
    if (!t->view_sql) {
        n->t = t;
        return true;
    }
    DbError scratch = {0};
    const Stmt *st = parse_kept(f->a, t->view_sql, t->temp, &scratch);
    if (!st || st->kind != ST_CREATE_VIEW) return false;
    n->q = st->view->select;
    n->scope = 0; /* (a view sees no WITH table) */
    if (t->ncols) {
        n->cols = arena_alloc(f->a, sizeof(char *) * (size_t)t->ncols);
        for (int i = 0; i < t->ncols; i++) n->cols[i] = t->cols[i].name;
        n->ncols = t->ncols;
    }
    return true;
}

static bool plain_columns(const Folded *q) {
    for (int i = 0; i < q->ncols; i++) {
        if (!q->cols[i]->star || q->cols[i]->star_out) return false;
    }
    return true;
}

static bool fold_query(Fold *f, const Named *n, int level, Folded *out);

/* The items of a query's FROM put where item `it` stands, after the nat
 * ones before it: joined as it was, on its condition `on`. Its WHERE is
 * tested first, as in SQLite (an error in another condition does not come up
 * for rows it leaves out). False if a LEFT JOIN cannot take them so. */
static bool splice(Fold *f, const FromItem *it, Folded *sub, int nat, Expr *on, FromItem *to, Expr **where) {
    const bool left = it->join == JOIN_LEFT && nat;
    if (left && (sub->nitems != 1 || !plain_columns(sub))) return false; /* (its row of NULLs has NULL for every column) */
    if (nat + sub->nitems > ITEMS && sub->nitems > 1) return false;
    shift_all(sub, nat);
    for (int i = 0; i < sub->nitems; i++) to[i] = sub->items[i];
    to[0].join = it->join;
    to[0].comma = it->comma;
    if (sub->nitems == 1) {
        to[0].on = left ? both(f->a, sub->where, on) : on;
        if (!left) *where = both(f->a, sub->where, *where);
    } else {
        *where = both(f->a, both(f->a, sub->where, *where), on);
    }
    return true;
}

static bool show(Fold *f, Folded *out, const char *name, Expr *e, int cap, bool as_is) {
    if (!e || out->ncols == cap) return false;
    if (!as_is) { /* a name taken before gets ":1" …, as in a stored result (unique_column_name) */
        const char *want = name;
        for (int n = 1, i = 0; i < out->ncols; i++) {
            if (!same(out->names[i], name)) continue;
            char *s = arena_alloc_raw(f->a, strlen(want) + 16);
            snprintf(s, strlen(want) + 16, "%s:%d", want, n++);
            name = s;
            i = -1;
        }
    }
    out->names[out->ncols] = name;
    out->cols[out->ncols++] = e;
    return true;
}

/* The result column an ORDER BY term names by number or alias, or -1. */
static int order_column(const Select *q, const Folded *out, const Expr *e) {
    int64_t num;
    if (term_number(e, &num)) return num >= 1 && num <= out->ncols ? (int)num - 1 : -1;
    if (e->kind != EX_COLUMN || e->table) return -1;
    for (int i = 0; i < q->ncols; i++) {
        if (q->cols[i].e->kind == EX_STAR) return -1;
        if (q->cols[i].alias && same(q->cols[i].alias, e->name)) return i;
    }
    return -1;
}

static bool foldable(const Select *q) {
    return !q->distinct && !q->ngroup && !q->having && !q->limit && !q->offset && !q->compound && !q->values && !q->nctes && !q->nwin && !q->nested &&
           q->nfrom > 0 && q->nfrom <= ITEMS;
}

/* Column c of r. */
static Expr *reached(Fold *f, const Reach *r, int c) {
    const Taking all = {f, NULL, 0, true, NULL, 0};
    if (r->sub) return fold_as_column(f->a, take(&all, r->sub->cols[c], 0));
    Expr *e = arena_alloc(f->a, sizeof *e);
    e->kind = EX_COLUMN;
    e->name = r->t->cols[c].name;
    e->star = c + 1;
    e->star_src = r->at;
    return e;
}

/* NATURAL JOIN and JOIN … USING of item j: the columns are equal, and its own
 * ones hidden (sources.c apply_using). NULL if something is wrong with it, else
 * the condition and `on`. */
static bool using_too(Fold *f, const FromItem *it, Reach *r, int j, Expr **on) {
    Reach *own = &r[j];
    const int ncols = own->t ? own->t->ncols : own->sub->ncols;
    if (it->natural || it->nusing) own->hidden = arena_alloc(f->a, sizeof(bool) * (size_t)(ncols + 1));
    for (int u = 0; u < (it->natural ? ncols : it->nusing); u++) {
        const char *name = !it->natural ? it->using_cols[u] : own->t ? own->t->cols[u].name : own->sub->names[u];
        const int c = reach_column(own, name);
        int left = -1, lc = -1;
        for (int i = 0; i < j && left < 0; i++) {
            lc = reach_column(&r[i], name);
            if (lc >= 0 && !(r[i].hidden && r[i].hidden[lc])) left = i;
        }
        if (it->natural && left < 0) continue;
        if (c < 0 || left < 0 || own->hidden[c]) return false;
        own->hidden[c] = true;
        Expr *eq = arena_alloc(f->a, sizeof *eq);
        eq->kind = EX_BINARY;
        eq->op = OP_EQ;
        eq->off = it->natural || !it->using_offs ? it->off : it->using_offs[u];
        if (!(eq->a = reached(f, &r[left], lc)) || !(eq->b = reached(f, own, c))) return false;
        *on = both(f->a, *on, eq);
    }
    return true;
}

/* A column of sub with a subquery in it that the conditions of a join name:
 * it would run for pairs of rows. (Stored, it runs once per row of sub.) */
static bool tested_often(const Select *q, Expr *where, const char *name, const Folded *sub) {
    return q->nfrom > 1 && fold_subs_named(q, where, name, sub->names, sub->cols, sub->ncols);
}

static bool fold_query(Fold *f, const Named *n, int level, Folded *out) {
    const Select *q = n->q;
    memset(out, 0, sizeof *out);
    if (level > LEVELS || !foldable(q)) return false;
    Reach *r = arena_alloc(f->a, sizeof *r * (size_t)q->nfrom);
    const Taking t = {f, r, 0, true, q, n->scope};
    Taking in = t;
    out->items = arena_alloc(f->a, sizeof(FromItem) * (ITEMS * 2));
    int cap = 0;
    for (int j = 0; j < q->nfrom; j++) {
        const FromItem *it = &q->from[j];
        Named named;
        if (it->real || !fold_named(f, it, n->scope, &named)) return false;
        r[j].name = it->alias ? it->alias : it->name;
        in.nr = j + 1;
        const int at = out->nitems;
        Folded *sub = NULL;
        if (named.q) {
            sub = arena_alloc(f->a, sizeof *sub);
            if (!fold_query(f, &named, level + 1, sub) || tested_often(q, q->where, r[j].name, sub)) return false;
            r[j].sub = sub;
            cap += sub->ncols;
        } else {
            r[j].t = named.t;
            r[j].at = at;
            cap += named.t->ncols;
        }
        if (at + (sub ? sub->nitems : 1) > ITEMS) return false;
        if (sub) { /* (its columns have their numbers here before the ON names them) */
            Folded moved = *sub;
            Expr *on = NULL;
            const bool ok = splice(f, it, &moved, at, NULL, &out->items[at], &out->where);
            if (!ok) return false;
            if ((it->on && !(on = take(&in, it->on, 0))) || !using_too(f, it, r, j, &on)) return false;
            FromItem *first = &out->items[at];
            if (sub->nitems == 1) first->on = both(f->a, first->on, on);
            else out->where = both(f->a, out->where, on);
            out->nitems += sub->nitems;
        } else {
            FromItem *x = &out->items[out->nitems++];
            *x = (FromItem){.name = named.t->name, .off = it->off, .alias = it->alias, .join = it->join, .comma = it->comma, .real = true,
                            .indexed_by = it->indexed_by, .indexed_by_off = it->indexed_by_off};
            if ((it->on && !(x->on = take(&in, it->on, 0))) || !using_too(f, it, r, j, &x->on)) return false;
        }
    }
    if (q->where) {
        Expr *w = take(&in, q->where, 0);
        if (!w) return false;
        out->where = both(f->a, out->where, w);
    }
    cap += q->ncols;
    out->names = arena_alloc(f->a, sizeof(char *) * (size_t)cap);
    out->cols = arena_alloc(f->a, sizeof(Expr *) * (size_t)cap);
    const Taking all = {f, NULL, 0, true, NULL, 0};
    for (int i = 0; i < q->ncols; i++) {
        const ResultCol *rc = &q->cols[i];
        if (rc->e->kind != EX_STAR) {
            Expr *e = take(&in, rc->e, 0);
            if (!e) return false;
            const char *name = rc->alias ? rc->alias : rc->text;
            if (!rc->alias && rc->e->kind == EX_COLUMN) { /* the table's spelling */
                name = e->star ? e->name : rc->e->name;
                for (int j = 0; j < in.nr && name; j++) {
                    for (int c = 0; r[j].sub && c < r[j].sub->ncols; c++) {
                        if (same(r[j].sub->names[c], rc->e->name)) name = r[j].sub->names[c];
                    }
                }
            }
            if (!name || !show(f, out, name, e, cap, n->cols)) return false;
            continue;
        }
        bool found = false;
        for (int j = 0; j < in.nr; j++) {
            if (rc->e->table && !(r[j].name && same(r[j].name, rc->e->table))) continue;
            found = true;
            for (int c = 0; c < (r[j].t ? r[j].t->ncols : r[j].sub->ncols); c++) {
                if (!rc->e->table && r[j].hidden && r[j].hidden[c]) continue;
                Expr *e = reached(f, &r[j], c);
                if (!e || !show(f, out, r[j].t ? r[j].t->cols[c].name : r[j].sub->names[c], e, cap, n->cols)) return false;
            }
        }
        if (!found) return false;
    }
    if (n->cols) {
        if (n->ncols != out->ncols) return false;
        out->names = n->cols;
    }
    out->order = q->norder ? arena_alloc(f->a, sizeof(OrderTerm) * (size_t)q->norder) : NULL;
    for (int i = 0; i < q->norder; i++) {
        const int c = order_column(q, out, q->order[i].e);
        int64_t num;
        if (c < 0 && term_number(q->order[i].e, &num)) return false;
        out->order[i] = q->order[i];
        out->order[i].e = c >= 0 ? take(&all, out->cols[c], 0) : take(&in, q->order[i].e, 0);
        if (!out->order[i].e) return false;
        fold_no_number(out->order[i].e);
    }
    out->norder = q->norder;
    if (!q->norder && q->nfrom == 1 && r[0].sub) { /* the only thing read keeps its order */
        out->order = r[0].sub->order;
        out->norder = r[0].sub->norder;
    }
    return true;
}

/* ---- the query that reads them ---- */

/* Are all aggregates in e count(), min() or max(), to which the order of the
 * rows is all one (SQLite's SQLITE_FUNC_ANYORDER)? */
static bool any_order(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_FUNC && !e->win) {
        const AggKind k = aggregate_kind(e);
        if (k != AGG_NONE && k != AGG_COUNT && k != AGG_COUNT_STAR && k != AGG_MIN && k != AGG_MAX) return false;
    }
    if (!any_order(e->a) || !any_order(e->b) || !any_order(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!any_order(e->args[i])) return false;
    }
    return true;
}

/* May q drop or take over the ORDER BY of the only thing it reads? */
static bool order_goes(const Select *q, bool joined) {
    if (q->nwin || !any_order(q->having)) return false;
    bool agg = q->ngroup || q->having;
    for (int i = 0; i < q->ncols; i++) {
        if (has_window(q->cols[i].e) || !any_order(q->cols[i].e)) return false;
        agg = agg || agg_find(q->cols[i].e);
    }
    for (int i = 0; i < q->norder; i++) {
        if (has_window(q->order[i].e) || !any_order(q->order[i].e)) return false;
    }
    return joined || q->norder || (!agg && !q->distinct);
}

void fold_idle_order(const Select *q, Select *sub) {
    const bool joined = q && q->nfrom > 1;
    if (!sub->norder || sub->limit || sub->offset || !q || !(joined || (q->norder && !q->order_idle)) || !order_goes(q, joined)) return;
    const Select *last = sub->compound ? sub->compound : sub;
    while (sub->compound && last->next) last = last->next;
    bool own = any_order(last->having); /* (SQLite looks at the subquery's aggregates, too) */
    for (int i = 0; i < last->ncols && own; i++) own = any_order(last->cols[i].e);
    for (int i = 0; i < sub->norder && own; i++) own = any_order(sub->order[i].e);
    sub->order_idle = own;
}

void fold_from(Db *db, Select *s, Arena *a, const EvalCtx *outer) {
    if (s->fold_tried || name_probe) return; /* (that one collects places in one text) */
    s->fold_tried = true;
    if (!db->plan) json_has_turn(s, a);
    ends_turn(db, s, a);
    bool any = false;
    for (int k = 0; k < s->nfrom; k++) {
        const FromItem *it = &s->from[k];
        if (it->is_func || it->natural || it->nusing || it->join == JOIN_RIGHT || it->join == JOIN_FULL) return;
        const Table *t = it->sub || db->ctes.len ? NULL : catalog_find(&db->catalog, it->name);
        any = any || it->sub || db->ctes.len || (t && t->view_sql);
    }
    if (s->nested) return;
    Fold f = {.db = db, .a = a, .outer = outer};
    if (!fold_one_rows(&f, s) && !any) return;
    if (fold_totals(&f, s) || fold_rows(&f, s) || fold_window_reads(&f, s)) return;
    FromItem *items = arena_alloc(a, sizeof *items * (size_t)(s->nfrom + ITEMS * s->nfrom));
    int n = 0;
    bool folded = false, union_limit = false, first = false;
    Named out;
    Expr *limit = NULL;
    if (fold_limit_out(&f, s, &out, &limit)) {
        const bool window = out.q->limit; /* (it stays a query of its own) */
        if (window) out.cols = NULL;
        if (window || s->from[0].sub) {
            s->from = fold_read_as(&f, &s->from[0], &out, (Select *)out.q);
            if (!window) s->limit = limit, limit = NULL;
        }
        if (window) return;
        union_limit = out.q->compound;
    } else if (fold_first_out(&f, s, &out, &limit)) {
        first = true;
    } else {
        limit = NULL;
    }
    for (int k = 0; k < s->nfrom; k++) {
        const FromItem *it = &s->from[k];
        Named named;
        Folded sub;
        f.nodes = 0;
        items[n] = *it;
        Expr *where = s->where;
        if ((it->indexed_by && *it->indexed_by) || !fold_named(&f, it, db->ctes.len, &named) || !named.q || (limit && !(named = out).q) || !fold_query(&f, &named, 1, &sub) || tested_often(s, where, it->alias ? it->alias : it->sub ? "" : it->name, &sub) ||
            (sub.norder && !order_goes(s, s->nfrom > 1)) || !splice(&f, it, &sub, n, it->on, &items[n], &where)) {
            items[n] = *it;
            if (limit && !first && fold_same_names(db, out.q, out.scope)) { /* (what cannot be merged is read without its LIMIT) */
                items[n] = *fold_read_as(&f, it, &out, (Select *)out.q);
                s->limit = limit;
                s->from = items;
            }
            n++;
            continue;
        }
        s->where = where;
        if (limit) s->limit = limit;
        Flat *flat = arena_alloc(a, sizeof *flat);
        *flat = (Flat){.name = it->alias ? it->alias : it->sub ? "" : it->name, .names = sub.names, .cols = sub.cols, .ncols = sub.ncols, .a = a,
                       .shared = arena_alloc(a, sizeof(Expr *) * (size_t)(sub.ncols + 1))};
        items[n].flat = flat;
        for (int i = 1; i < sub.nitems; i++) items[n + i].part = true;
        n += sub.nitems;
        folded = true;
        if (sub.norder && s->nfrom == 1 && !s->norder) {
            s->order = sub.order;
            s->norder = sub.norder;
        }
    }
    if (!folded && union_limit) fold_rows(&f, s); /* (its LIMIT is that of s now) */
    if (!folded) return;
    s->from = items;
    s->nfrom = n;
}
