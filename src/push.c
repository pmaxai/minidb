/* What a query wants of a subquery, view or WITH table in its FROM that is
 * not folded into it (fold.c), told to that one before it runs and stores
 * its rows:
 *
 * - conditions on its columns that hold for all the rows of a group, a
 *   partition or the result alike, added to its WHERE: SELECT … FROM (SELECT
 *   customer, sum(amount) … GROUP BY customer) x WHERE x.customer = 5;
 * - conditions on its aggregates, added to its HAVING;
 * - WHERE rn <= 3 for its row_number() or rank() rn (Select.rn_most,
 *   wintop.c), and the ORDER BY one of its columns with a LIMIT over what
 *   that leaves (Select.rn_lead);
 * - the LIMIT of a query that does nothing else with it.
 *
 * Of a compound each core is told on its own (which core's column a
 * condition is on, its place among the first core's says), and the query's
 * ORDER BY with a LIMIT goes to all of it (compound.c limit_cores).
 *
 * On the syntax tree, once per subquery. The query tests its conditions as
 * ever, so what is left as it was costs time only. */
#include "aggregate.h"
#include "ast_copy.h"
#include "catalog.h"
#include "exec_int.h"
#include "functions.h"
#include "parser.h"

#include <string.h>

typedef struct Push {
    Db *db;
    Arena *a;
    const Select *by;   /* the query that reads … */
    const FromItem *it; /* … this item: */
    Select *sub;
    const char *const *names; /* its columns' names, where a view or WITH table lists them */
    int nnames;
    const Select *head; /* a core of a compound: the first one, whose names count (NULL: no compound) */
    bool sets;          /* … with UNION, INTERSECT or EXCEPT, which keep one of the rows that are equal */
    bool filled;        /* the conditions now told stand behind an outer join that gives the item rows of NULLs */
    bool all;           /* … every condition has gone in, on a stored column that all cores keep alike */
    bool sure;          /* … every condition has gone in, and is a comparison with a number */
} Push;

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

static const char *called(const FromItem *it) { return it->alias ? it->alias : it->sub ? "" : it->name; }

/* The stored table a FROM item names, or NULL. */
static const Table *stored(Db *db, const FromItem *it) {
    if (it->is_func || it->sub || it->flat || it->part) return NULL;
    for (size_t i = 0; i < db->ctes.len && !it->real; i++) {
        if (same(((const Cte *)db->ctes.items[i])->name, it->name)) return NULL;
    }
    const Table *t = catalog_find(&db->catalog, it->name);
    return t && !t->view_sql && !t->fts && !(it->stored && t->temp) ? t : NULL;
}

/* Is there a column of that name in the item? 1, 0, or -1: not known. */
static int item_has(Db *db, const FromItem *it, const char *name) {
    const Table *t = stored(db, it);
    if (!t || it->natural || it->nusing) return -1;
    return table_find_column(t, name) >= 0;
}

/* Result column number pos of q (from 0; in a * those of its tables count):
 * its expression, *name what q calls it; NULL: none, or not known. */
static const Expr *column_at(const Push *p, const Select *q, int pos, const char **name) {
    for (int i = 0; i < q->ncols; i++) {
        const ResultCol *rc = &q->cols[i];
        if (rc->e->kind != EX_STAR) {
            if (pos-- > 0) continue;
            *name = rc->alias ? rc->alias : rc->e->kind == EX_COLUMN ? rc->e->name : rc->text;
            return rc->e;
        }
        for (int k = 0; k < q->nfrom; k++) {
            const FromItem *it = &q->from[k];
            if (rc->e->table && !same(called(it), rc->e->table)) continue;
            const Table *t = stored(p->db, it);
            if (!t || it->natural || it->nusing) return NULL;
            if (pos >= t->ncols) {
                pos -= t->ncols;
                continue;
            }
            Expr *e = arena_alloc(p->a, sizeof *e);
            e->kind = EX_COLUMN;
            e->off = rc->e->off;
            e->end = rc->e->end;
            e->name = *name = t->cols[pos].name;
            e->table = called(it);
            return e;
        }
    }
    return NULL;
}

/* The place among the first core's columns of the one called name, or -1. */
static int place_of(const Push *p, const char *name) {
    for (int i = 0; i < p->nnames; i++) {
        if (same(p->names[i], name)) return i;
    }
    const char *has;
    for (int i = 0; !p->nnames && column_at(p, p->head, i, &has); i++) {
        if (same(has, name)) return i;
    }
    return -1;
}

/* The expression of the first result column of that name (of the subquery's
 * own names), or NULL. */
static const Expr *result_column(const Push *p, const char *name) {
    const Select *q = p->sub;
    const char *own;
    if (p->head) {
        const int at = place_of(p, name);
        return at < 0 ? NULL : column_at(p, q, at, &own);
    }
    for (int i = 0; i < p->nnames; i++) {
        if (i >= q->ncols || q->cols[i].e->kind == EX_STAR) return NULL;
        if (same(p->names[i], name)) return q->cols[i].e;
    }
    if (p->nnames) return NULL;
    for (int i = 0; i < q->ncols; i++) {
        const ResultCol *rc = &q->cols[i];
        if (rc->e->kind != EX_STAR) {
            if (same(rc->alias ? rc->alias : rc->e->kind == EX_COLUMN ? rc->e->name : rc->text, name)) return rc->e;
            continue;
        }
        for (int k = 0; k < q->nfrom; k++) {
            const FromItem *it = &q->from[k];
            if (rc->e->table && !same(called(it), rc->e->table)) continue;
            const int has = item_has(p->db, it, name);
            if (has < 0) return NULL;
            if (!has) continue;
            Expr *e = arena_alloc(p->a, sizeof *e);
            e->kind = EX_COLUMN;
            e->off = rc->e->off;
            e->end = rc->e->end;
            e->name = name;
            e->table = called(it);
            return e;
        }
    }
    return NULL;
}

/* The column of the subquery that e, in the reading query, names. */
static const Expr *column_named(const Push *p, const Expr *e) {
    if (e->kind != EX_COLUMN || e->star) return NULL;
    for (int k = 0; k < p->by->nfrom; k++) {
        const FromItem *it = &p->by->from[k];
        if (it->natural || it->nusing) return NULL;
        if (e->table && (it == p->it) != same(called(it), e->table)) return NULL;
    }
    return result_column(p, e->name);
}

static bool one_of(const Expr *e, Expr *const *list, int n) {
    for (int i = 0; i < n; i++) {
        if (expr_alike(e, list[i])) return true;
    }
    return false;
}

/* e is among the GROUP BY terms, as written, by its alias or its number. */
static bool grouped_by(const Push *p, const Expr *e) {
    const Select *q = p->sub;
    if (one_of(e, q->group, q->ngroup)) return true;
    for (int i = 0; i < q->ngroup; i++) {
        const Expr *g = q->group[i];
        int64_t num;
        if (term_number(g, &num)) {
            bool star = num < 1 || num > q->ncols;
            for (int k = 0; !star && k < num; k++) star = q->cols[k].e->kind == EX_STAR;
            if (!star && q->cols[num - 1].e == e) return true;
        }
        if (g->kind != EX_COLUMN || g->table) continue;
        for (int c = 0; c < q->ncols; c++) {
            if (q->cols[c].e != e || !q->cols[c].alias || !same(q->cols[c].alias, g->name)) continue;
            int has = 0; /* (a column of that name comes before the alias) */
            for (int k = 0; k < q->nfrom && !has; k++) has = item_has(p->db, &q->from[k], g->name);
            if (!has) return true;
        }
    }
    return false;
}

/* Every window function in x has e in its PARTITION BY. */
static bool partitioned_by(const Select *q, const Expr *x, const Expr *e) {
    if (!x) return true;
    if (x->win) {
        const WindowSpec *w = x->win;
        bool in = false;
        for (int depth = 0; w && !in && depth < 10; depth++) { /* OVER name, (name …): the WINDOW clause's */
            in = one_of(e, w->part, w->npart);
            const char *name = w->ref ? w->ref : w->base;
            w = NULL;
            for (int i = 0; name && i < q->nwin && !w; i++) {
                if (same(q->win_names[i], name)) w = q->win_specs[i];
            }
        }
        if (!in) return false;
    }
    if (!partitioned_by(q, x->a, e) || !partitioned_by(q, x->b, e) || !partitioned_by(q, x->c, e)) return false;
    for (int i = 0; i < x->nargs; i++) {
        if (!partitioned_by(q, x->args[i], e)) return false;
    }
    return true;
}

/* A condition on e keeps or drops whole groups and partitions. */
static bool moves_in(const Push *p, const Expr *e) {
    const Select *q = p->sub;
    if (q->limit || q->offset || q->compound || q->values || (!q->nfrom && !p->head)) return false;
    bool aggs = q->having != NULL;
    for (int i = 0; i < q->ncols; i++) aggs = aggs || agg_find(q->cols[i].e);
    if ((q->ngroup || aggs) && !grouped_by(p, e)) return false;
    for (int i = 0; i < q->ncols; i++) {
        if (!partitioned_by(q, q->cols[i].e, e)) return false;
    }
    for (int i = 0; i < q->norder; i++) {
        if (!partitioned_by(q, q->order[i].e, e)) return false;
    }
    return true;
}

/* e gives the same value when it is computed again (subqueries: not looked at). */
static bool steady(const Expr *e) {
    if (!e) return true;
    if (e->sub || e->win || e->rown || e->nagg_order || e->agg_filter) return false;
    if (e->kind == EX_FUNC && aggregate_kind(e) == AGG_NONE) {
        DbError scratch = {0};
        const FuncDef *d = check_function(e, &scratch);
        if (!d || d->nondet || same(e->name, "embed")) return false;
    }
    for (int i = 0; i < e->nargs; i++) {
        if (!steady(e->args[i])) return false;
    }
    return steady(e->a) && steady(e->b) && steady(e->c);
}

/* A condition on e, an aggregate, may as well be one of HAVING. */
static bool on_groups(const Push *p, const Expr *e) {
    const Select *q = p->sub;
    if (p->head || !q->ngroup || q->limit || q->offset || q->compound || q->values || !agg_find(e) || !steady(e)) return false;
    for (int i = 0; i < q->ncols; i++) {
        if (has_window(q->cols[i].e)) return false;
    }
    for (int i = 0; i < q->norder; i++) {
        if (has_window(q->order[i].e)) return false;
    }
    return true;
}

static void add_to(const Push *p, Expr **where, Expr *term) {
    Expr *w = *where;
    if (w) {
        Expr *both = arena_alloc(p->a, sizeof *both);
        both->kind = EX_BINARY;
        both->op = OP_AND;
        both->off = w->off;
        both->end = w->end;
        both->a = w;
        both->b = term;
        term = both;
    }
    *where = term;
}

static void add(Push *p, Expr *term) { add_to(p, &p->sub->where, term); }

/* rn <= N, rn = N, rn BETWEEN 1 AND N on a window function: only so many of
 * its first rows are wanted. */
static void first_only(Push *p, const Expr *rn, OpKind op, const Expr *n) {
    if (n->kind != EX_LITERAL || n->lit.type != VT_INT || (op != OP_EQ && op != OP_LE && op != OP_LT)) return;
    int64_t most = n->lit.u.i;
    if (op == OP_LT && most > INT64_MIN) most--;
    if (most < 1) most = 1;
    if (p->sub->rn_most && (p->sub->rn != rn || p->sub->rn_most <= most)) return;
    if (p->sub->limit || p->sub->offset || p->sub->distinct) return;
    p->sub->rn = rn;
    p->sub->rn_most = most;
}

/* The operands of a term with a column in one of them and constants in the
 * others: true for none if that column is NULL. NULL: not such a term. */
static Expr *const *one_column(const Expr *t) {
    if (t->rown) return NULL;
    switch (t->kind) {
    case EX_BINARY:
        if (t->op == OP_IS && t->b->kind == EX_LITERAL && t->b->lit.type != VT_NULL) return &t->a;
        if (t->op < OP_EQ || t->op > OP_GE || t->op == OP_IS || t->op == OP_ISNOT) return NULL;
        return t->a->kind == EX_COLUMN ? &t->a : &t->b;
    case EX_IN: return t->sub ? NULL : &t->a;
    case EX_BETWEEN: case EX_LIKE: return &t->a;
    default: return NULL;
    }
}

/* The number a stored numeric column of the reading query's tables must
 * equal, as that column would hold it: … WHERE c.id = 5 (NULL: none). */
static const Expr *held(const Push *p, const Expr *w, const Expr *col) {
    if (!w || col->kind != EX_COLUMN || col->star) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = held(p, w->a, col);
        return e ? e : held(p, w->b, col);
    }
    if (w->kind != EX_BINARY || w->op != OP_EQ) return NULL;
    const Expr *c = w->a->kind == EX_COLUMN ? w->a : w->b, *n = c == w->a ? w->b : w->a;
    if (c->kind != EX_COLUMN || c->star || !same(c->name, col->name) || !c->table != !col->table || (c->table && !same(c->table, col->table))) return NULL;
    if (n->kind != EX_LITERAL || (n->lit.type != VT_INT && n->lit.type != VT_REAL)) return NULL;
    const Table *t = NULL;
    int at = -1;
    for (int k = 0; k < p->by->nfrom; k++) {
        const FromItem *it = &p->by->from[k];
        if (it->natural || it->nusing) return NULL;
        if (col->table && !same(called(it), col->table)) continue;
        if (it == p->it) continue; /* (an unqualified name of both would be ambiguous) */
        const Table *s = stored(p->db, it);
        if (!s) return NULL;
        const int c2 = table_find_column(s, col->name);
        if (c2 < 0) continue;
        if (t) return NULL;
        t = s;
        at = c2;
    }
    if (!t) return NULL;
    const Affinity aff = t->cols[at].aff;
    if (aff != AFF_INTEGER && aff != AFF_REAL && aff != AFF_NUMERIC) return NULL;
    Expr *cast = arena_alloc(p->a, sizeof *cast); /* (compared as the column is) */
    cast->kind = EX_CAST;
    cast->cast_aff = aff;
    cast->off = n->off;
    cast->end = n->end;
    cast->a = (Expr *)n;
    return cast;
}

/* The stored column that e, in q, is, or NULL. */
static const Column *stored_column(const Push *p, const Select *q, const Expr *e) {
    const Column *c = NULL;
    for (int k = 0; e && e->kind == EX_COLUMN && k < q->nfrom; k++) {
        if (e->table && !same(called(&q->from[k]), e->table)) continue;
        const Table *t = stored(p->db, &q->from[k]);
        const int at = t ? table_find_column(t, e->name) : -1;
        if (!t || (at >= 0 && c)) return NULL;
        if (at >= 0) c = &t->cols[at];
    }
    return c;
}

/* The first COLLATE in e, or NULL. */
static const Expr *collate_in(const Expr *e) {
    if (!e || e->sub || e->kind == EX_COLLATE) return e && !e->sub ? e : NULL;
    const Expr *c = collate_in(e->a);
    if (!c) c = collate_in(e->b);
    if (!c) c = collate_in(e->c);
    for (int i = 0; i < e->nargs && !c; i++) c = collate_in(e->args[i]);
    return c;
}

/* The collation of x, a result of core c: a column's own also through CAST
 * and +, as in SQLite. */
static int result_coll(const Push *p, const Select *c, const Expr *x) {
    while (x && (x->kind == EX_CAST || (x->kind == EX_UNARY && x->op == OP_POS))) x = x->a;
    if (x && x->kind == EX_COLUMN) {
        const Column *k = stored_column(p, c, x);
        return k ? k->coll : 0;
    }
    const Expr *by = collate_in(x);
    return by ? by->coll : 0;
}

/* Does the column that e names have the same affinity and collation in
 * every core, *stored: as a stored one? Then each core's compares as the
 * whole compound's does. (With sets values that are equal must look alike, too:
 * no 1 and 1.0, no 'a' and 'A'.) */
static bool kept_alike(const Push *p, const Expr *e, bool *stored) {
    const int at = place_of(p, e->name);
    int aff = -2, coll = 0;
    *stored = true;
    if (at < 0) return false;
    for (const Select *c = p->head; c; c = c->next) {
        const char *name;
        const Expr *x = c->values ? NULL : column_at(p, c, at, &name);
        const Column *k = stored_column(p, c, x);
        if (!x || (!k && (x->kind == EX_COLUMN || x->kind == EX_COLLATE || x->kind == EX_CAST || x->kind == EX_SUBQUERY))) return false;
        if (!k && result_coll(p, c, x)) return false; /* (+name) */
        const int is = k ? k->no_aff ? -1 : (int)k->aff : -1, by = k ? k->coll : 0;
        if (p->sets && (is == -1 || is == AFF_NONE || by)) return false;
        if (aff != -2 && (is != aff || by != coll)) return false;
        aff = is;
        coll = by;
        *stored = *stored && k;
    }
    return true;
}

/* Do all cores' columns compare as bytes? Else SQLite tells the cores of a
 * UNION, INTERSECT or EXCEPT no conditions. */
static bool binary(const Push *p) {
    for (const Select *c = p->head; c; c = c->next) {
        const char *name;
        const Expr *x;
        for (int i = 0; !c->values && (x = column_at(p, c, i, &name)); i++) {
            if (result_coll(p, c, x)) return false;
        }
    }
    return true;
}

/* e reads columns of item `of` alone (or none). */
static bool reads_only(const Push *p, const Expr *e, const FromItem *of) {
    if (!e) return true;
    if (e->sub || e->win) return false;
    if (e->kind == EX_COLUMN) {
        for (int k = 0; k < p->by->nfrom; k++) {
            const FromItem *it = &p->by->from[k];
            if (e->star || it->natural || it->nusing) return false;
            if (e->table ? (it == of) != same(called(it), e->table) : item_has(p->db, it, e->name) != (it == of)) return false;
        }
        return true;
    }
    if (!reads_only(p, e->a, of) || !reads_only(p, e->b, of) || !reads_only(p, e->c, of)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!reads_only(p, e->args[i], of)) return false;
    }
    return true;
}

/* The terms of w that read item `of` alone, joined by AND to *own; *few: one
 * of them compares a column with a constant for equality. */
static void terms_of(const Push *p, const Expr *w, const FromItem *of, Expr **own, bool *few) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        terms_of(p, w->a, of, own, few);
        terms_of(p, w->b, of, own, few);
        return;
    }
    if (!reads_only(p, w, of)) return;
    Expr *c = fold_copy(p->db, p->a, w, true);
    if (!c) return;
    if (w->kind == EX_BINARY && w->op == OP_EQ && !w->rown) {
        const Expr *l = w->a, *r = w->b;
        *few = *few || (l->kind == EX_COLUMN && r->kind == EX_LITERAL) || (r->kind == EX_COLUMN && l->kind == EX_LITERAL);
    }
    if (*own) {
        Expr *both = arena_alloc(p->a, sizeof *both);
        *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = *own, .b = c, .off = (*own)->off, .end = (*own)->end};
        c = both;
    }
    *own = c;
}

/* Does the subquery read a table where fewer rows are worth another look at
 * the partner's? (Small ones keep SQLite's order of rows, too.) */
static bool reads_many(const Push *p) {
    for (int k = 0; k < p->sub->nfrom; k++) {
        const Table *t = stored(p->db, &p->sub->from[k]);
        if (t && (table_cold(t) ? t->root_rows : t->rows.len) > LARGE_TABLE_ROWS) return true;
    }
    return false;
}

/* x.customer = c.id where the query's own terms on c leave few rows (c.email
 * = '…'): x.customer is one of their ids, x's column e so IN (SELECT id FROM
 * customers c WHERE …). NULL: not so. */
static Expr *partners(const Push *p, const Expr *e, const Expr *col) {
    const FromItem *of = NULL;
    for (int k = 0; k < p->by->nfrom; k++) {
        const FromItem *it = &p->by->from[k];
        if (it != p->it && reads_only(p, col, it)) of = it;
        if (it->join == JOIN_RIGHT || it->join == JOIN_FULL) return NULL;
    }
    const Table *t = of ? stored(p->db, of) : NULL;
    if (!t || of->indexed_by || !reads_many(p)) return NULL;
    const int at = table_find_column(t, col->name);
    const Column *mine = stored_column(p, p->sub, e), *theirs = at < 0 ? NULL : &t->cols[at];
    if (!mine || !theirs || mine->coll || theirs->coll || mine->no_aff || theirs->no_aff) return NULL;
    if (mine->aff != theirs->aff && !(mine->aff >= AFF_NUMERIC && theirs->aff >= AFF_NUMERIC)) return NULL;
    if (mine->aff == AFF_NONE) return NULL;
    Expr *own = NULL;
    bool few = false;
    terms_of(p, p->by->where, of, &own, &few);
    for (int k = 0; k < p->by->nfrom; k++) {
        const FromItem *o = &p->by->from[k];
        if (o->on && (o->join == JOIN_INNER || o->join == JOIN_CROSS)) terms_of(p, o->on, of, &own, &few);
    }
    if (!few) return NULL;
    Select *s = arena_alloc(p->a, sizeof *s);
    s->off = col->off;
    s->ncols = 1;
    s->cols = arena_alloc(p->a, sizeof *s->cols);
    s->cols[0] = (ResultCol){fold_copy(p->db, p->a, col, true), NULL, "k"};
    s->nfrom = 1;
    s->from = arena_alloc(p->a, sizeof *s->from);
    s->from[0] = (FromItem){.name = of->name, .off = of->off, .schema = of->schema, .stored = of->stored, .alias = of->alias, .join = JOIN_INNER, .real = true};
    s->where = own;
    Expr *in = arena_alloc(p->a, sizeof *in);
    *in = (Expr){.kind = EX_IN, .off = col->off, .end = col->end, .a = fold_copy(p->db, p->a, e, true), .sub = s, .in = arena_alloc(p->a, sizeof *in->in)};
    return s->cols[0].e && in->a ? in : NULL;
}

static int collation(const Push *p, const Select *core, int at) {
    const char *name;
    return core->values ? 0 : result_coll(p, core, column_at(p, core, at, &name));
}

/* The columns of the compound that x names become p->sub's own expressions,
 * under the collation of the first core's; *other: one compares otherwise
 * there than as a column of the compound. False: not all of x can go in. */
static bool to_core(const Push *p, Expr *x, bool *other) {
    if (!x) return true;
    if (x->kind == EX_COLUMN) {
        const Expr *e = column_named(p, x);
        bool plain;
        Expr *own = e && moves_in(p, e) && !e->win ? fold_copy(p->db, p->a, e, true) : NULL;
        if (!own) return false;
        *other = *other || !kept_alike(p, x, &plain);
        const int at = place_of(p, x->name), coll = collation(p, p->head, at);
        const uint32_t off = x->off, end = x->end;
        if (coll == collation(p, p->sub, at)) *x = *own;
        else *x = (Expr){.kind = EX_COLLATE, .a = own, .coll = coll};
        x->off = off;
        x->end = end;
        return true;
    }
    if (!to_core(p, x->a, other) || !to_core(p, x->b, other) || !to_core(p, x->c, other)) return false;
    for (int i = 0; i < x->nargs; i++) {
        if (!to_core(p, x->args[i], other)) return false;
    }
    return true;
}

/* x IN (SELECT id FROM t): a copy of it; NULL: something else, or a UNION
 * (whose cores SQLite tells no conditions with subqueries). */
static Expr *in_column(const Push *p, const Expr *t) {
    const Select *s = t->kind == EX_IN && !t->rown ? t->sub : NULL;
    if (!s || p->sets || s->nfrom != 1 || s->ncols != 1 || s->where || s->compound || s->values || s->ngroup || s->having || s->limit || s->nctes || !stored_column(p, s, s->cols[0].e)) return NULL;
    const FromItem *of = &s->from[0];
    Select *q = arena_alloc(p->a, sizeof *q);
    *q = (Select){.off = s->off, .ncols = 1, .nfrom = 1, .cols = arena_alloc(p->a, sizeof *q->cols), .from = arena_alloc(p->a, sizeof *q->from)};
    q->cols[0] = (ResultCol){fold_copy(p->db, p->a, s->cols[0].e, true), NULL, s->cols[0].text};
    q->from[0] = (FromItem){.name = of->name, .off = of->off, .schema = of->schema, .stored = of->stored, .alias = of->alias, .join = JOIN_INNER, .real = true};
    Expr *in = arena_alloc(p->a, sizeof *in);
    *in = (Expr){.kind = EX_IN, .off = t->off, .end = t->end, .negated = t->negated, .a = fold_copy(p->db, p->a, t->a, true), .sub = q, .in = arena_alloc(p->a, sizeof *in->in)};
    return q->cols[0].e && in->a ? in : NULL;
}

/* A condition on columns that compare otherwise in some core: each core tests
 * it as its own column compares, and the query as the whole compound's does;
 * in SQLite, too, a row has to pass both. */
static bool tested_twice(Push *p, const Expr *t) {
    if (p->filled || (p->sets && !binary(p))) return false;
    Expr *c = t->sub ? in_column(p, t) : fold_copy(p->db, p->a, t, true);
    bool other = false;
    if (!c || !to_core(p, c, &other) || !other) return false;
    add(p, c);
    return true;
}

/* One term of the reading query's conditions. */
static void term(Push *p, const Expr *t) {
    if (t->kind == EX_BINARY && t->op == OP_AND) {
        term(p, t->a);
        term(p, t->b);
        return;
    }
    if (p->head && tested_twice(p, t)) {
        p->all = false;
        return;
    }
    Expr *const *at = one_column(t);
    const Expr *e = at ? column_named(p, *at) : NULL;
    const bool sure = p->sure && t->kind == EX_BINARY && (t->b->kind == EX_LITERAL ? t->b : t->a)->kind == EX_LITERAL &&
                      ((t->b->kind == EX_LITERAL ? t->b : t->a)->lit.type == VT_INT || (t->b->kind == EX_LITERAL ? t->b : t->a)->lit.type == VT_REAL);
    p->sure = false;
    Expr eq;
    if (t->kind == EX_BINARY && t->op == OP_EQ && t->a->kind == EX_COLUMN && t->b->kind == EX_COLUMN) { /* x.customer = c.id */
        if (!e) { /* (c.id = x.customer) */
            at = at == &t->a ? &t->b : &t->a;
            e = column_named(p, *at);
        }
        const Expr *other = at == &t->a ? t->b : t->a, *n = e ? held(p, p->by->where, other) : NULL;
        if (!n) {
            Expr *in = e && !p->head && !e->win && moves_in(p, e) ? partners(p, e, other) : NULL;
            if (in) add(p, in);
            p->all = false;
            return;
        }
        eq = *t;
        if (at == &t->a) eq.b = (Expr *)n;
        else eq.a = (Expr *)n;
        at = at == &t->a ? &eq.a : &eq.b;
        t = &eq;
    }
    if (!e) {
        p->all = false;
        return;
    }
    bool plain;
    if (p->head && !kept_alike(p, *at, &plain)) {
        p->all = false;
        return;
    }
    if (e->kind == EX_FUNC && e->win) {
        p->all = false;
        if (t->kind == EX_BETWEEN && !t->negated) first_only(p, e, OP_LE, t->c);
        if (t->kind != EX_BINARY) return;
        const bool turned = at == &t->b;
        const OpKind op = !turned ? t->op : t->op == OP_GT ? OP_LT : t->op == OP_GE ? OP_LE : t->op == OP_EQ ? OP_EQ : OP_NONE;
        first_only(p, e, op == OP_IS ? OP_EQ : op, turned ? t->a : t->b);
        return;
    }
    const bool in = moves_in(p, e);
    if (!in && !on_groups(p, e)) {
        p->all = false;
        return;
    }
    Expr *c = arena_alloc(p->a, sizeof *c);
    *c = *t;
    if (t->in) c->in = arena_alloc(p->a, sizeof *c->in);
    Expr *const *from[3] = {&t->a, &t->b, &t->c};
    Expr **to[3] = {&c->a, &c->b, &c->c};
    for (int i = 0; i < 3; i++) {
        if (!*from[i]) continue;
        *to[i] = from[i] == at && !in ? ast_copy_expr(p->a, e, NULL, NULL) : fold_copy(p->db, p->a, from[i] == at ? e : *from[i], from[i] == at);
        if (!*to[i]) return;
    }
    if (t->nargs) c->args = arena_alloc(p->a, sizeof(Expr *) * (size_t)t->nargs);
    for (int i = 0; i < t->nargs; i++) {
        if (!(c->args[i] = fold_copy(p->db, p->a, t->args[i], false))) return;
    }
    add_to(p, in ? &p->sub->where : &p->sub->having, c);
    p->sure = sure;
}

static bool number(const Expr *e, int64_t *n) {
    if (e->kind != EX_LITERAL || e->lit.type != VT_INT || e->lit.u.i < 0) return false;
    *n = e->lit.u.i;
    return true;
}

static Expr *literal(Arena *a, int64_t n, const Expr *at) {
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = EX_LITERAL;
    e->lit = v_int(n);
    e->off = at->off;
    e->end = at->end;
    return e;
}

/* The query does nothing but show the first rows (ordered: in an order of
 * its own, which the compound is told, too). */
static void limit_too(Push *p, bool ordered) {
    const Select *s = p->by;
    Select *q = p->sub;
    int64_t n, skip = 0;
    if (s->nfrom != 1 || !s->limit || s->compound || s->values || s->distinct || s->ngroup || s->having || !s->norder != !ordered ||
        q->limit || q->offset || q->values) {
        return;
    }
    if (!number(s->limit, &n) || (s->offset && !number(s->offset, &skip)) || n > INT64_MAX - skip) return;
    for (int i = 0; i < s->ncols; i++) {
        if (agg_find(s->cols[i].e) || has_window(s->cols[i].e)) return;
    }
    OrderTerm *by = ordered ? arena_alloc(p->a, sizeof *by * (size_t)s->norder) : NULL;
    for (int i = 0; ordered && i < s->norder; i++) {
        const Expr *e = s->order[i].e;
        bool plain;
        if (e->kind != EX_COLUMN || e->star || (e->table && !same(called(p->it), e->table)) || !kept_alike(p, e, &plain) || !plain) return;
        for (int c = 0; c < s->ncols; c++) { /* (a result column's name comes before the subquery's) */
            if (s->cols[c].alias && !e->table && same(s->cols[c].alias, e->name)) return;
        }
        by[i] = s->order[i];
        by[i].e = literal(p->a, place_of(p, e->name) + 1, e);
    }
    if (ordered) q->order = by, q->norder = s->norder;
    q->limit = literal(p->a, n + skip, s->limit);
}

/* Does t say no more than that rn is at most rn_most? */
static bool only_rn(const Push *p, const Expr *t) {
    const Expr *c = t->kind == EX_BINARY && (t->op == OP_EQ || t->op == OP_LE || t->op == OP_LT) ? t->a : NULL;
    if (!c || c->kind != EX_COLUMN || c->star || (c->table && !same(called(p->it), c->table)) || result_column(p, c->name) != p->sub->rn) return false;
    return t->op != OP_EQ || p->sub->rn_most == 1;
}

/* SELECT … FROM (… row_number() OVER (PARTITION BY doc ORDER BY d) AS rn …)
 * WHERE rn = 1 ORDER BY d LIMIT 10: the subquery hears of the rest, too. */
static void lead_too(Push *p) {
    const Select *s = p->by;
    Select *q = p->sub;
    int64_t n, skip = 0;
    if (!q->rn_most || s->nfrom != 1 || !s->limit || !s->norder || s->compound || s->distinct || s->ngroup || s->having || !s->where || !only_rn(p, s->where)) return;
    if (!number(s->limit, &n) || (s->offset && !number(s->offset, &skip)) || n > 10000 || skip > 10000) return;
    for (int i = 0; i < s->ncols; i++) {
        if (agg_find(s->cols[i].e) || has_window(s->cols[i].e)) return;
    }
    const Expr *e = s->order[0].e;
    int64_t at;
    if (term_number(e, &at)) {
        for (int i = 0; i < s->ncols; i++) {
            if (s->cols[i].e->kind == EX_STAR) return;
        }
        if (at < 1 || at > s->ncols) return;
        e = s->cols[at - 1].e;
    }
    for (int i = 0; i < s->ncols && e->kind == EX_COLUMN && !e->table; i++) { /* (a result's name comes before the subquery's) */
        if (!s->cols[i].alias || !same(s->cols[i].alias, e->name)) continue;
        e = s->cols[i].e;
        break;
    }
    if (e->kind != EX_COLUMN || e->star || (e->table && !same(called(p->it), e->table))) return;
    const Expr *own = result_column(p, e->name);
    bool there = false; /* (else it is a copy, which nobody binds) */
    for (int i = 0; i < q->ncols; i++) there = there || q->cols[i].e == own;
    if (!own || !there) return;
    q->lead = arena_alloc(p->a, sizeof *q->lead);
    *q->lead = s->order[0];
    q->lead->e = (Expr *)own;
    q->rn_lead = n + skip;
}

static void conditions(Push *p) {
    const Select *s = p->by;
    bool filled = p->it->join == JOIN_LEFT;
    for (int k = 0; k < s->nfrom; k++) filled = filled || s->from[k].join == JOIN_RIGHT || s->from[k].join == JOIN_FULL;
    p->filled = filled;
    if (s->where) term(p, s->where);
    for (int k = 0; k < s->nfrom; k++) {
        const FromItem *o = &s->from[k];
        p->filled = filled && o != p->it; /* (its own ON is tested before) */
        if (o->on && (o->join == JOIN_INNER || o->join == JOIN_CROSS || (o == p->it && o->join == JOIN_LEFT))) term(p, o->on);
    }
}

const Expr *push_core_column(Db *db, Arena *a, const Select *q, int pos, const char **name) {
    const Push p = {.db = db, .a = a};
    return column_at(&p, q, pos, name);
}

const Column *push_stored_column(Db *db, Arena *a, const Select *q, const Expr *x) {
    const Push p = {.db = db, .a = a};
    return stored_column(&p, q, x);
}

int push_collation(Db *db, Arena *a, const Select *q, const Expr *x) {
    const Push p = {.db = db, .a = a};
    return result_coll(&p, q, x);
}

void push_into(EvalCtx *ctx, const FromItem *it, Select *sub, const char *const *names, int nnames) {
    const Select *s = ctx->sel;
    if (!s || !sub || sub->pushed || sub->ran || sub->nested || name_probe) return;
    sub->pushed = true;
    Push p = {.db = ctx->db, .a = ctx->arena, .by = s, .it = it, .sub = sub, .names = names, .nnames = nnames, .all = true, .sure = true};
    if (!sub->compound) {
        conditions(&p);
        lead_too(&p);
        if (!s->where || p.sure) limit_too(&p, false);
        return;
    }
    for (const Select *c = sub->compound; c->next; c = c->next) p.sets = p.sets || c->next_op != CO_UNION_ALL;
    p.head = sub->compound;
    for (Select *c = sub->compound; c && !sub->limit && !sub->offset; c = c->next) {
        p.sub = c;
        if (c->nctes || c->values) p.all = false; /* (its names may mean other tables; it has no WHERE) */
        else conditions(&p);
    }
    p.sub = sub;
    if (s->where && !p.all) return;
    limit_too(&p, s->norder > 0);
}
