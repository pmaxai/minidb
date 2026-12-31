/* Queries on a UNION ALL (a subquery, a view, a WITH table) go into its
 * cores, so that its rows need not be stored first.
 *
 * SELECT count(*), sum(k) FROM (A UNION ALL B): the totals of A and of B,
 * put together, instead of the totals of the rows of both stored somewhere
 * (SQLite does so for count(*) alone):
 *
 *   SELECT sum(m0), sum(m1) FROM (SELECT count(*) AS m0, sum(k) AS m1 FROM (A)
 *     UNION ALL SELECT count(*), sum(k) FROM (B))
 *
 * where A and B are folded in turn, so a table's own count, copies and
 * indexes answer. On the syntax tree (fold.c). Only where the totals of
 * parts make the same total: count() of anything, min() and max() of
 * columns that compare as bytes, sum(), total() and avg() of stored INTEGER
 * columns (sums of reals would round otherwise).
 *
 * SELECT x, … FROM (A UNION ALL B) WHERE c ORDER BY … LIMIT n becomes
 *
 *   SELECT x, … FROM (A) WHERE c UNION ALL SELECT x, … FROM (B) WHERE c ORDER BY … LIMIT n
 *
 * as in SQLite (its rule 17), if the columns have the same affinity and
 * collation in all cores. */
#include "aggregate.h"
#include "ast_copy.h"
#include "exec_int.h"
#include "fold_int.h"
#include "itemcols.h"

#include <stdio.h>
#include <string.h>

enum { CALLS = 8, CORES = 64 };

/* The UNION ALL that a query reads, alone or joined with others. */
typedef struct Union {
    Fold *f;
    const Select *s;     /* the query, */
    int k;               /* … of whose FROM items it is this one */
    const Select *head;  /* the first core */
    const char *alias;   /* of the FROM item */
    const char **names;  /* its columns */
    int ncols;
} Union;

typedef struct Totals {
    const Union *u;
    const Expr *call[CALLS]; /* the aggregates of the parts: this call, … */
    AggKind kind[CALLS]; /* … as this one, … */
    int at[CALLS], n;    /* … of this column (-1: count(*)); */
    bool sum[CALLS];     /* … it makes a sum(), an error if it is too large, and not only a total() or avg() */
} Totals;

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* The place of the column called name, or -1. */
static int place(const Union *u, const char *name) {
    for (int i = 0; i < u->ncols; i++) {
        if (same(u->names[i], name)) return i;
    }
    return -1;
}

/* Does c pass its rows on one by one? */
static bool one_by_one(const Select *c) {
    if (c->distinct || c->ngroup || c->having || c->nwin) return false;
    for (int i = 0; i < c->ncols; i++) {
        if (agg_find(c->cols[i].e) || has_window(c->cols[i].e)) return false;
    }
    return true;
}

/* No name in *at, or in its subqueries, is this one. */
static bool not_there(void *ud, Expr **at) {
    const Expr *e = *at;
    if (e->kind == EX_COLUMN && !e->table && same(e->name, ud)) return false;
    return fold_below((Expr *)e, not_there, ud) && (!e->sub || fold_each(e->sub, true, not_there, ud));
}

/* Core c's columns may have the names of the UNION's: its conditions use no
 * other name that c gives one of them. */
static bool may_rename(const Union *u, const Select *c) {
    bool counts = true; /* (after a * the places are not known) */
    for (int i = 0; i < c->ncols; i++) {
        const char *own = c->cols[i].alias;
        const Expr *e = c->cols[i].e;
        counts = counts && e->kind != EX_STAR;
        if (own && e->kind == EX_COLUMN && same(own, e->name)) continue; /* (the name of a column it reads, still) */
        if (own && !(counts && same(own, u->names[i])) && !fold_each((Select *)c, true, not_there, (void *)own)) return false;
    }
    return true;
}

static Select *copy(Arena *a, const Select *q);

/* n is a query that passes on rows of a UNION ALL, SELECT x FROM (A UNION ALL
 * B) WHERE c: n becomes SELECT x FROM (A) WHERE c UNION ALL …. */
static bool layer(Fold *f, Named *n) {
    const Select *q = n->q;
    Named in;
    if (q->nfrom != 1 || q->distinct || q->ngroup || q->having || q->norder || q->limit || q->offset || q->values || q->nctes || q->nwin || q->nested) return false;
    if (f->layers == LEVELS || !fold_named(f, &q->from[0], n->scope, &in) || !in.q || !fold_same_names(f->db, q, n->scope)) return false;
    Select *all = copy(f->a, q);
    f->layers++;
    const bool done = fold_rows(f, all);
    f->layers--;
    if (!done || !all->compound || all->norder) return false;
    n->q = all;
    return true;
}

/* Does c, a core, read its rows from one that groups or sorts them? */
static bool costly(const Select *c) {
    for (; c && !c->compound; c = c->nfrom == 1 ? c->from[0].sub : NULL) {
        if (!one_by_one(c)) return true;
        for (int k = 0; k < c->nfrom && c->nfrom > 1; k++) {
            if (c->from[k].sub) return true;
        }
    }
    return c != NULL;
}

/* The cores from c on, those of a core that reads another UNION ALL in its place. */
static const Select *cores_within(Fold *f, const Select *c, size_t scope) {
    const Select *head = c;
    bool any = false;
    Select *all = NULL, **to = &all;
    for (; c; c = c->next) {
        Named n = {.q = c, .scope = scope};
        const bool one = c->nfrom == 1 && !c->nvalues && !c->compound && !c->nctes && !c->norder && !c->limit && !c->offset && one_by_one(c);
        const Select *own = one && layer(f, &n) ? n.q->compound : NULL;
        any = any || own;
        for (const Select *x = own ? own : c; x; x = own ? x->next : NULL) {
            *to = arena_alloc(f->a, sizeof **to);
            **to = *x;
            if (!own || !x->next) (*to)->next_op = c->next_op;
            to = &(*to)->next;
        }
        *to = NULL;
    }
    return any ? all : head;
}

/* Item k of s is such a UNION ALL. */
static bool union_at(Fold *f, const Select *s, int k, Union *u) {
    enum { MOST = 300 };
    const FromItem *it = &s->from[k];
    Named n;
    if (it->is_func || (it->join != JOIN_INNER && it->join != JOIN_CROSS) || it->indexed_by || it->natural || it->nusing) return false;
    if (!fold_named(f, it, f->db->ctes.len, &n) || !n.q || (!n.q->compound && !layer(f, &n)) || n.q->norder || n.q->limit || n.q->offset || n.q->nctes) return false;
    *u = (Union){.f = f, .s = s, .k = k, .head = n.q->compound, .alias = it->alias ? it->alias : it->sub ? "" : it->name};
    ItemCols own;
    query_cols(f->db, f->a, u->head, n.scope, &own);
    u->head = cores_within(f, u->head, n.scope);
    if (own.more || !own.n || own.n > MOST || (n.ncols && n.ncols != own.n)) return false;
    u->ncols = own.n;
    u->names = n.ncols ? n.cols : own.names;
    for (int i = 0; i < u->ncols; i++) {
        for (int j = 0; j < i; j++) {
            if (same(u->names[i], u->names[j])) return false;
        }
    }
    int cores = 0;
    for (const Select *c = u->head; c; c = c->next, cores++) {
        if (cores == CORES || c->nvalues || c->compound || c->nctes || c->norder || c->limit || c->offset || (c->next && c->next_op != CO_UNION_ALL)) return false;
        if (!fold_same_names(f->db, c, n.scope) || (n.scope != f->db->ctes.len && costly(c))) return false; /* (a WITH table's rows may be read twice) */
        query_cols(f->db, f->a, c, n.scope, &own);
        if (own.more || own.n != u->ncols || !may_rename(u, c)) return false;
    }
    return true;
}

/* A copy of q, which is not bound yet (a WITH table may be read twice). */
static Select *copy(Arena *a, const Select *q) {
    const Expr whole = {.kind = EX_SUBQUERY, .off = q->off, .end = q->off, .sub = (Select *)q};
    return ast_copy_expr(a, &whole, NULL, NULL)->sub;
}

/* Core c alone, its columns under the names of the UNION's. */
static Select *core(const Union *u, const Select *c) {
    Arena *a = u->f->a;
    Select one = *c;
    one.next = NULL;
    Select *q = copy(a, &one);
    ResultCol *cols = arena_alloc(a, sizeof *cols * (size_t)u->ncols);
    for (int i = 0; i < u->ncols; i++) {
        cols[i] = (ResultCol){(Expr *)query_col(u->f->db, a, q, u->f->db->ctes.len, i), u->names[i], NULL};
    }
    q->cols = cols;
    q->ncols = u->ncols;
    return q;
}

static const char *part_name(Arena *a, int i) {
    char s[24];
    const int n = snprintf(s, sizeof s, "m%d", i);
    return arena_strndup(a, s, (size_t)n);
}

static Expr *node(Arena *a, ExprKind kind, const Expr *at) {
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = kind;
    e->off = at->off;
    e->end = at->end;
    return e;
}

static Expr *call_of(Arena *a, const char *name, Expr *arg, const Expr *at) {
    Expr *e = node(a, EX_FUNC, at);
    e->name = name;
    e->args = arena_alloc(a, sizeof *e->args);
    e->args[0] = arg;
    e->nargs = 1;
    return e;
}

static Expr *column(Arena *a, const char *name, const Expr *at) {
    Expr *e = node(a, EX_COLUMN, at);
    e->name = name;
    return e;
}

typedef struct Within {
    const Union *u;
    const Select *sub; /* the subquery that an expression is in (NULL: s) */
    bool agg;          /* … in an aggregate's arguments */
} Within;

/* False: an aggregate in a subquery sums a column of the UNION ALL, (SELECT
 * sum(o.amount)): it is one of s, over the rows of all cores. */
static bool sums_inside(void *ud, Expr **at) {
    const Within *w = ud;
    Expr *e = *at;
    if (e->kind == EX_COLUMN && w->agg && (e->table ? same(e->table, w->u->alias) : place(w->u, e->name) >= 0)) {
        for (int i = 0; i < w->sub->nfrom; i++) {
            const FromItem *it = &w->sub->from[i];
            ItemCols own;
            if (e->table ? same(item_called(it), e->table) : !item_cols(w->u->f->db, w->u->f->a, w->sub, it, w->u->f->db->ctes.len, &own) || own.more) return e->table != NULL;
            for (int c = 0; !e->table && c < own.n; c++) {
                if (same(own.names[c], e->name)) return true;
            }
        }
        return false;
    }
    Within in = *w;
    in.agg = w->sub && (w->agg || (e->kind == EX_FUNC && !e->win && aggregate_kind(e) != AGG_NONE));
    if (!fold_below(e, sums_inside, &in)) return false;
    if (!e->sub) return true;
    for (Select *c = e->sub->compound ? e->sub->compound : e->sub; c; c = e->sub->compound ? c->next : NULL) {
        if (!fold_each(c, true, sums_inside, &(Within){w->u, c, false})) return false;
    }
    return true;
}

static bool sums_own(const Union *u) {
    Within w = {.u = u};
    Select none = *u->s; /* (its results and ORDER BY) */
    none.nfrom = 0;
    none.where = NULL;
    return fold_each(&none, false, sums_inside, &w);
}

/* s reads a UNION ALL, maybe with other tables: every row of the result is
 * of one core. */
static bool union_of(Fold *f, const Select *s, Union *u) {
    if (!s->nfrom || s->ngroup || s->having || s->nwin || s->distinct || s->compound || s->nvalues || s->nested || !s->ncols) return false;
    bool any = false;
    for (int k = 0; k < s->nfrom; k++) {
        const FromItem *it = &s->from[k];
        if (it->join == JOIN_RIGHT || it->join == JOIN_FULL || it->natural || it->nusing || it->flat || it->part) return false;
        any = any || it->sub || !it->is_func;
    }
    for (int k = 0; any && k < s->nfrom; k++) {
        if (union_at(f, s, k, u)) return sums_own(u);
    }
    return false;
}

/* s's FROM with core c instead of the UNION ALL. */
static FromItem *from_core(const Union *u, const Select *c) {
    FromItem *from = arena_alloc(u->f->a, sizeof *from * (size_t)u->s->nfrom);
    memcpy(from, u->s->from, sizeof *from * (size_t)u->s->nfrom);
    FromItem *it = &from[u->k];
    if (!it->alias && !it->sub) it->alias = it->name;
    it->name = NULL;
    it->names = NULL;
    it->sub = core(u, c);
    return from;
}

/* The aggregate `kind` of column at, one per part: how the parts' come
 * together (`with`); NULL: too many. */
static Expr *part(Totals *t, const Expr *call, AggKind kind, int at, const char *with) {
    Arena *a = t->u->f->a;
    int i = 0;
    while (i < t->n && (t->kind[i] != kind || t->at[i] != at)) i++;
    if (i == CALLS) return NULL;
    if (i == t->n) {
        t->call[i] = call;
        t->kind[i] = kind;
        t->at[i] = at;
        t->n++;
    }
    t->sum[i] = t->sum[i] || with[0] == 's';
    return call_of(a, with, column(a, part_name(a, i), call), call);
}

/* The stored column that column at of core c is, or NULL. */
static const Column *stored(const Union *u, const Select *c, int at) {
    const Table *t;
    return item_stored(u->f->db, u->f->a, c, u->f->db->ctes.len, query_col(u->f->db, u->f->a, c, u->f->db->ctes.len, at), &t);
}

/* Column at of core c compares as bytes. */
static bool as_bytes(const Union *u, const Select *c, int at) { return !item_collation(u->f->db, u->f->a, c, u->f->db->ctes.len, at, NULL, u->f->outer); }

/* Does column at compare alike in every core (as push.c kept_alike)? */
static bool alike(const Union *u, int at) {
    int aff = -2, coll = 0;
    for (const Select *c = u->head; c; c = c->next) {
        const Expr *x = query_col(u->f->db, u->f->a, c, u->f->db->ctes.len, at);
        const Column *k = stored(u, c, at);
        if (!c->nfrom || !x) return false;
        if (!k && (x->kind == EX_COLUMN || x->kind == EX_COLLATE || x->kind == EX_CAST || x->kind == EX_SUBQUERY)) return false;
        if (!k && !as_bytes(u, c, at)) return false; /* (+name) */
        const int is = k ? k->no_aff ? -1 : (int)k->aff : -1, by = k ? k->coll : 0;
        if (aff != -2 && (is != aff || by != coll)) return false;
        aff = is;
        coll = by;
    }
    return true;
}

/* In every core, is column at one that may be summed in parts (whole), or
 * compared as bytes? */
static bool all_cores(const Union *u, int at, bool whole) {
    for (const Select *c = u->head; c; c = c->next) {
        if (!as_bytes(u, c, at)) return false;
        if (whole) {
            const Column *k = stored(u, c, at);
            if (!k || k->no_aff || k->aff != AFF_INTEGER) return false;
        }
    }
    return true;
}

/* e with its aggregates taken from the parts'; NULL: it reads more. */
static Expr *merged(Totals *t, const Expr *e) {
    Arena *a = t->u->f->a;
    if (e->kind == EX_LITERAL) return fold_copy(t->u->f->db, a, e, false);
    if (e->sub || e->win || e->kind == EX_COLUMN || e->kind == EX_STAR) return NULL;
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) {
        const AggKind k = aggregate_kind(e);
        if (e->distinct || e->agg_filter || e->nagg_order || e->nargs > 1) return NULL;
        if (k == AGG_COUNT_STAR || (k == AGG_COUNT && !e->nargs)) return part(t, e, AGG_COUNT_STAR, -1, "sum");
        if (e->nargs != 1) return NULL;
        const Expr *x = e->args[0];
        if (x->kind != EX_COLUMN || x->star || (x->table ? !same(x->table, t->u->alias) : t->u->s->nfrom > 1)) return NULL;
        const int at = place(t->u, x->name);
        if (at < 0) return NULL;
        if (k == AGG_COUNT) return part(t, e, k, at, "sum");
        if (k == AGG_MIN || k == AGG_MAX) return alike(t->u, at) && all_cores(t->u, at, false) ? part(t, e, k, at, k == AGG_MIN ? "min" : "max") : NULL;
        if ((k != AGG_SUM && k != AGG_TOTAL && k != AGG_AVG) || !all_cores(t->u, at, true)) return NULL;
        Expr *sum = part(t, e, AGG_SUM, at, k == AGG_SUM ? "sum" : "total");
        if (k != AGG_AVG || !sum) return sum;
        Expr *q = node(a, EX_BINARY, e);
        q->op = OP_DIV;
        q->a = sum;
        q->b = part(t, e, AGG_COUNT, at, "sum");
        return q->b ? q : NULL;
    }
    if (e->kind != EX_BINARY && e->kind != EX_UNARY && e->kind != EX_CAST) return NULL;
    Expr *c = arena_alloc(a, sizeof *c);
    *c = *e;
    if (e->a && !(c->a = merged(t, e->a))) return NULL;
    if (e->b && !(c->b = merged(t, e->b))) return NULL;
    return e->c || e->nargs ? NULL : c;
}

/* SELECT the parts' aggregates FROM (core c alone). */
static Select *totals_of(const Totals *t, const Select *c) {
    static const char *const names[] = {[AGG_COUNT] = "count", [AGG_SUM] = "sum", [AGG_MIN] = "min", [AGG_MAX] = "max"};
    Arena *a = t->u->f->a;
    Select *q = arena_alloc(a, sizeof *q);
    q->off = t->u->s->off;
    q->kept = t->u->s->kept;
    q->cols = arena_alloc(a, sizeof *q->cols * (size_t)t->n);
    q->ncols = t->n;
    for (int i = 0; i < t->n; i++) {
        const Expr *at = t->call[i];
        q->cols[i] = (ResultCol){t->at[i] < 0 ? (Expr *)at : call_of(a, names[t->kind[i]], at->args[0], at), part_name(a, i), NULL};
        if (t->kind[i] == AGG_SUM && !t->sum[i]) q->cols[i].e->of_total = true;
    }
    q->from = from_core(t->u, c);
    q->nfrom = t->u->s->nfrom;
    q->where = t->u->s->where;
    return copy(a, q);
}

static bool names_alike(void *ud, Expr **at);

/* The conditions of s say the same of a core's rows as of the UNION's. */
static bool conditions_alike(Union *u) {
    for (int i = 0; i < u->s->nfrom; i++) {
        if (u->s->from[i].on && !names_alike(u, &u->s->from[i].on)) return false;
        for (int j = 0; j < u->s->from[i].nargs; j++) {
            if (!names_alike(u, &u->s->from[i].args[j])) return false;
        }
    }
    Expr *w = u->s->where;
    return !w || names_alike(u, &w);
}

bool fold_totals(Fold *f, Select *s) {
    Union u;
    if (s->norder || s->limit || s->offset || !s->ncols) return false;
    for (int i = 0; i < s->ncols; i++) {
        if (!s->cols[i].e || !agg_find(s->cols[i].e)) return false;
    }
    if (!union_of(f, s, &u) || !conditions_alike(&u)) return false;
    Totals t = {.u = &u};
    ResultCol *cols = arena_alloc(f->a, sizeof *cols * (size_t)s->ncols);
    for (int i = 0; i < s->ncols; i++) {
        Expr *e = merged(&t, s->cols[i].e);
        if (!e) return false;
        cols[i] = (ResultCol){e, s->cols[i].alias, s->cols[i].text};
    }
    Select *all = arena_alloc(f->a, sizeof *all), **to = &all->compound;
    for (const Select *c = u.head; c; c = c->next) {
        *to = totals_of(&t, c);
        (*to)->next_op = CO_UNION_ALL;
        to = &(*to)->next;
    }
    FromItem *from = arena_alloc(f->a, sizeof *from);
    *from = (FromItem){.off = s->from[u.k].off, .sub = all};
    s->cols = cols;
    s->from = from;
    s->nfrom = 1;
    s->where = NULL;
    return true;
}

/* ---- rows ---- */

/* All columns named in *at, and in its subqueries, compare alike. */
static bool names_alike(void *ud, Expr **at) {
    const Union *u = ud;
    const Expr *e = *at;
    if (e->win || (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE && !e->sub && e->agg_out)) return false;
    if (e->kind == EX_COLUMN) {
        const int i = e->table && !same(e->table, u->alias) ? -1 : place(u, e->name);
        return !e->star && (i < 0 || alike(u, i));
    }
    return fold_below((Expr *)e, names_alike, ud) && (!e->sub || fold_each(e->sub, true, names_alike, ud));
}

typedef VEC(ResultCol) ResultCols;

/* ORDER BY result column number at, under e's collation if it says one. */
static Expr *number_as(Arena *a, int at, const Expr *e) {
    Expr *by = node(a, EX_LITERAL, e);
    by->lit = v_int(at);
    if (e->kind != EX_COLLATE) return by;
    Expr *c = arena_alloc(a, sizeof *c);
    *c = *e;
    c->a = by;
    return c;
}

/* Which result column, from 1, is meant by ORDER BY e? 0: none. */
static int result_of(const Union *u, const Select *s, const Expr *e) {
    int at = 1;
    for (int i = 0; u->s->nfrom > 1 && i < s->ncols; i++) {
        if (s->cols[i].e->kind == EX_STAR && (!s->cols[i].e->table || !same(s->cols[i].e->table, u->alias))) return 0; /* (how many are they?) */
    }
    if (e->kind == EX_LITERAL) return !e->bound && !e->truefalse && e->lit.type == VT_INT && e->lit.u.i > 0 && e->lit.u.i <= 2000 ? (int)e->lit.u.i : 0;
    for (int i = 0; i < s->ncols && e->kind == EX_COLUMN && !e->table; i++) { /* (its name comes first) */
        const ResultCol *rc = &s->cols[i];
        if (rc->alias && same(rc->alias, e->name)) return at;
        at += rc->e->kind == EX_STAR ? u->ncols : 1;
    }
    at = 1;
    for (int i = 0; i < s->ncols; i++) {
        const ResultCol *rc = &s->cols[i];
        if (rc->e->kind == EX_STAR) {
            const int k = e->kind == EX_COLUMN && (!e->table || same(e->table, u->alias)) ? place(u, e->name) : -1;
            if (k >= 0) return at + k;
            at += u->ncols;
        } else {
            if (e->kind == EX_COLUMN && rc->e->kind == EX_COLUMN && same(e->name, rc->e->name) &&
                (!e->table || !rc->e->table ? u->s->nfrom == 1 || !e->table == !rc->e->table : same(e->table, rc->e->table))) return at;
            at++;
        }
    }
    return 0;
}

/* The result columns one by one, a * as the UNION's; false: a * of others. */
static bool columns_of(const Union *u, ResultCols *to) {
    for (int i = 0; i < u->s->ncols; i++) {
        const ResultCol *rc = &u->s->cols[i];
        if (rc->e->kind != EX_STAR) {
            vec_push(to, ((ResultCol){rc->e, rc->alias ? rc->alias : rc->e->kind == EX_COLUMN ? rc->e->name : rc->text, rc->text}));
            continue;
        }
        if (rc->e->table ? !same(rc->e->table, u->alias) : u->s->nfrom > 1) return false;
        for (int j = 0; j < u->ncols; j++) {
            Expr *e = column(u->f->a, u->names[j], rc->e);
            e->table = rc->e->table;
            vec_push(to, ((ResultCol){e, u->names[j], NULL}));
        }
    }
    return true;
}

/* What e names if only the result has a column of that name, or NULL. */
static const ResultCol *result_named(const Union *u, const Expr *e) {
    for (int i = 0; e->kind == EX_COLUMN && !e->table && i < u->s->ncols; i++) {
        const ResultCol *rc = &u->s->cols[i];
        if (rc->alias && same(rc->alias, e->name) && place(u, e->name) < 0) return rc;
    }
    return NULL;
}

/* No name in a subquery could be one of those. */
static bool not_named(void *ud, Expr **at) {
    return !result_named(ud, *at) && (!(*at)->sub || fold_each((*at)->sub, true, not_named, ud)) && fold_below(*at, not_named, ud);
}

/* A name in ORDER BY's expression that only the result has becomes what it stands for. */
static bool name_result(void *ud, Expr **at) {
    const Union *u = ud;
    const ResultCol *rc = result_named(u, *at);
    if ((*at)->sub) return not_named(ud, at);
    if (!rc) return fold_below(*at, name_result, ud);
    if (u->s->nfrom > 1) return false; /* (or a column of another table?) */
    *at = ast_copy_expr(u->f->a, rc->e, NULL, NULL);
    return true;
}

/* s sorts by what it does not show: its cores show that, too, and s reads
 * the sorted rows: SELECT x FROM (SELECT x, y FROM A UNION ALL … ORDER BY 2). */
static bool show_all(Union *u, Select *s, OrderTerm *order, ResultCols *cols) {
    Arena *a = u->f->a;
    if (!columns_of(u, cols)) return false;
    const int shown = (int)cols->len;
    for (int i = 0; i < s->norder; i++) {
        if (order[i].e) continue;
        const Expr *e = s->order[i].e;
        Expr *x = ast_copy_expr(a, e->kind == EX_COLLATE ? e->a : e, NULL, NULL);
        if (x->kind == EX_LITERAL || agg_find(x) || has_window(x) || !name_result(u, &x) || !names_alike(u, &x)) return false;
        vec_push(cols, ((ResultCol){x, NULL, NULL}));
        order[i].e = number_as(a, (int)cols->len, e);
    }
    ResultCol *outer = arena_alloc(a, sizeof *outer * (size_t)shown);
    for (size_t i = 0; i < cols->len; i++) {
        ResultCol *rc = &cols->items[i];
        if (i < (size_t)shown) outer[i] = (ResultCol){column(a, part_name(a, (int)i), rc->e), rc->alias, rc->text};
        rc->alias = part_name(a, (int)i);
    }
    Select *all = arena_alloc(a, sizeof *all);
    *all = (Select){.off = s->off, .order = order, .norder = s->norder, .limit = s->limit, .offset = s->offset};
    s->cols = outer;
    s->ncols = shown;
    s->from = arena_alloc(a, sizeof *s->from);
    s->from[0] = (FromItem){.off = u->s->off, .sub = all};
    return true;
}

bool fold_rows(Fold *f, Select *s) {
    Union u;
    if (s->step || !union_of(f, s, &u)) return false; /* (step: as in SQLite; cte.c looks for its table in it) */
    for (int i = 0; i < s->ncols; i++) {
        Expr *e = s->cols[i].e;
        if (!e || (e->kind != EX_STAR && (agg_find(e) || has_window(e) || !names_alike(&u, &e)))) return false;
    }
    for (int i = 0; i < u.ncols; i++) { /* (else the UNION's columns have an affinity of their own to what reads them) */
        if (!alike(&u, i)) return false;
    }
    if (!conditions_alike(&u)) return false;
    OrderTerm *order = arena_alloc(f->a, sizeof *order * (size_t)(s->norder + 1));
    bool hidden = false;
    for (int i = 0; i < s->norder; i++) {
        const Expr *e = s->order[i].e;
        const int at = result_of(&u, s, e->kind == EX_COLLATE ? e->a : e);
        order[i] = s->order[i];
        order[i].e = at ? number_as(f->a, at, e) : NULL;
        hidden = hidden || !at;
    }
    const Select was = *s; /* (u.s: as it was) */
    u.s = &was;
    ResultCols cols = {0};
    if (hidden && !show_all(&u, s, order, &cols)) {
        vec_free(&cols);
        *s = was;
        return false;
    }
    Select *all = NULL, **to = &all;
    for (const Select *c = u.head; c; c = c->next) {
        const Select one = {.off = was.off, .kept = was.kept, .cols = hidden ? cols.items : was.cols, .ncols = hidden ? (int)cols.len : was.ncols,
                            .from = from_core(&u, c), .nfrom = was.nfrom, .where = was.where, .height = was.height, .core = true};
        *to = copy(f->a, &one);
        (*to)->next_op = CO_UNION_ALL;
        to = &(*to)->next;
    }
    vec_free(&cols);
    s->where = NULL;
    if (hidden) { /* (s reads the rest, sorted) */
        s->from[0].sub->compound = all;
        s->from[0].sub->own_sort = true;
        s->nfrom = 1;
        s->order = NULL;
        s->limit = s->offset = NULL;
        s->norder = 0;
        return true;
    }
    s->compound = all;
    s->order = order;
    s->cols = NULL;
    s->from = NULL;
    s->ncols = s->nfrom = 0;
    return true;
}
