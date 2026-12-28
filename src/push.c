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
#include "astwalk.h"
#include "itemcols.h"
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
    size_t sees;        /* the WITH tables it sees */
    ItemCols shown;     /* … its own names for them */
    const Select *head; /* a core of a compound: the first one, whose names count (NULL: no compound) */
    bool sets;          /* … with UNION, INTERSECT or EXCEPT, which keep one of the rows that are equal */
    bool filled;        /* the conditions now told stand behind an outer join that gives the item rows of NULLs */
    bool all;           /* … every condition has gone in, on a stored column that all cores keep alike */
    bool sure;          /* … every condition has gone in, and is a comparison with a number */
} Push;

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* Is there a column of that name in item k of q? 1, 0, or -1: not known. */
static int item_has(const Push *p, const Select *q, int k, const char *name) {
    ItemCols c;
    if (!item_cols(p->db, p->a, q, &q->from[k], q == p->by ? p->db->ctes.len : p->sees, &c)) return -1;
    for (int i = 0; i < c.n; i++) {
        if (same(c.names[i], name)) return 1;
    }
    return 0;
}

/* Result number pos of the subquery, or of core q of it. */
static const Expr *shown_at(const Push *p, const Select *q, int pos) { return query_col(p->db, p->a, q, p->sees, pos); }

/* The place among its columns (the first core's, of a compound) of the one
 * called name, or -1. */
static int place_of(const Push *p, const char *name) {
    for (int i = 0; i < p->nnames; i++) {
        if (same(p->names[i], name)) return i;
    }
    for (int i = 0; !p->nnames && i < p->shown.n; i++) {
        if (same(p->shown.names[i], name)) return i;
    }
    return -1;
}

/* The expression of the first result column of that name (of the subquery's
 * own names), or NULL. */
static const Expr *result_column(const Push *p, const char *name) {
    const int at = place_of(p, name);
    return at < 0 ? NULL : shown_at(p, p->sub, at);
}

/* The column of the subquery that e, in the reading query, names. */
static const Expr *column_named(const Push *p, const Expr *e) {
    if (e->kind != EX_COLUMN || e->star) return NULL;
    for (int k = 0; k < p->by->nfrom; k++) {
        const FromItem *it = &p->by->from[k];
        if (it->natural || it->nusing) return NULL;
        if (it->part) continue;
        if (e->table && (it == p->it) != same(item_called(it), e->table)) return NULL;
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
            for (int k = 0; k < q->nfrom && !has; k++) has = item_has(p, q, k, g->name);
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

/* The stored column that col, a column of one of the reading query's other
 * items, is, or NULL. */
static const Column *other_column(const Push *p, const Expr *col) {
    const Table *t;
    for (int k = 0; k < p->by->nfrom; k++) {
        if (p->by->from[k].natural || p->by->from[k].nusing) return NULL;
    }
    return item_stored(p->db, p->a, p->by, p->db->ctes.len, col, &t);
}

/* c is written as col is. */
static bool same_name(const Expr *c, const Expr *col) {
    return c->kind == EX_COLUMN && !c->star && same(c->name, col->name) && !c->table == !col->table && (!c->table || same(c->table, col->table));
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
    if (!same_name(c, col)) return NULL;
    if (n->kind != EX_LITERAL || (n->lit.type != VT_INT && n->lit.type != VT_REAL)) return NULL;
    const Column *k = other_column(p, col);
    if (!k || k->no_aff) return NULL;
    const Affinity aff = k->aff;
    if (aff != AFF_INTEGER && aff != AFF_REAL && aff != AFF_NUMERIC) return NULL;
    Expr *cast = arena_alloc(p->a, sizeof *cast); /* (compared as the column is) */
    cast->kind = EX_CAST;
    cast->cast_aff = aff;
    cast->off = n->off;
    cast->end = n->end;
    cast->a = (Expr *)n;
    return cast;
}

/* The stored column that e, in q (the subquery, or a core of it), is, or NULL. */
static const Column *stored_column(const Push *p, const Select *q, const Expr *e) {
    const Table *of;
    return item_stored(p->db, p->a, q, p->sees, e, &of);
}

/* The collation of x, a result of core c. */
static int result_coll(const Push *p, const Select *c, const Expr *x) { return result_collation(x, stored_column(p, c, bare_column(x))); }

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
        const Expr *x = shown_at(p, c, at);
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

/* May t, a comparison (one_column) with e, a result of the subquery, be true
 * for one of two values that its groups, partitions or DISTINCT take as equal
 * and false for the other? LIKE '4' for 4 and 4.0, = 'a' COLLATE BINARY for
 * 'a' and 'A' of a NOCASE column. */
static bool parts_equals(const Push *p, const Expr *t, const Expr *e) {
    const Select *q = p->sub;
    bool one = q->ngroup || q->distinct;
    for (int i = 0; i < q->ncols && !one; i++) one = has_window(q->cols[i].e);
    if (!one) return false;
    const Column *k = stored_column(p, q, e);
    if (t->kind == EX_LIKE) return !k || k->no_aff || k->aff == AFF_NONE || k->coll;
    return result_coll(p, q, e) && expr_has_kind(t, EX_COLLATE);
}

/* … which UNION, INTERSECT and EXCEPT take as equal? */
static bool parts_rows(const Push *p, const Expr *t) {
    if (!t) return false;
    bool stored;
    if (t->kind == EX_COLUMN) return !kept_alike(p, t, &stored);
    if (parts_rows(p, t->a) || parts_rows(p, t->b) || parts_rows(p, t->c)) return true;
    for (int i = 0; i < t->nargs; i++) {
        if (parts_rows(p, t->args[i])) return true;
    }
    return false;
}

/* Do all cores' columns compare as bytes? Else SQLite tells the cores of a
 * UNION, INTERSECT or EXCEPT no conditions. */
static bool binary(const Push *p) {
    for (const Select *c = p->head; c; c = c->next) {
        for (int i = 0; !c->values && i < p->shown.n; i++) {
            const Expr *x = shown_at(p, c, i);
            if (!x || result_coll(p, c, x)) return false;
        }
    }
    return !p->shown.more;
}

/* e reads columns of item `of` alone (or none). */
static bool reads_only(const Push *p, const Expr *e, const FromItem *of) {
    if (!e) return true;
    if (e->sub || e->win) return false;
    if (e->kind == EX_COLUMN) {
        for (int k = 0; k < p->by->nfrom; k++) {
            const FromItem *it = &p->by->from[k];
            if (e->star || it->natural || it->nusing) return false;
            if (!it->part && (e->table ? (it == of) != same(item_called(it), e->table) : item_has(p, p->by, k, e->name) != (it == of))) return false;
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
    enum { SOME = 100 };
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
    if (w->kind == EX_IN && !w->sub && !w->negated && !w->rown && w->nargs <= SOME && w->a->kind == EX_COLUMN) {
        bool all = true;
        for (int i = 0; i < w->nargs; i++) all = all && w->args[i]->kind == EX_LITERAL;
        *few = *few || all;
    }
    if (*own) {
        Expr *both = arena_alloc(p->a, sizeof *both);
        *both = (Expr){.kind = EX_BINARY, .op = OP_AND, .a = *own, .b = c, .off = (*own)->off, .end = (*own)->end};
        c = both;
    }
    *own = c;
}

/* May the values of two stored columns that are equal stand for each other in
 * comparisons? */
static bool alike(const Column *mine, const Column *theirs) {
    if (!mine || !theirs || mine->coll || theirs->coll || mine->no_aff || theirs->no_aff || mine->aff == AFF_NONE) return false;
    return mine->aff == theirs->aff || (mine->aff >= AFF_NUMERIC && theirs->aff >= AFF_NUMERIC);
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
    const Table *t = of ? item_table(p->db, of, p->db->ctes.len) : NULL; /* (small tables keep SQLite's order of rows) */
    if (!t || of->indexed_by || !query_reads_large(p->db, p->a, p->sub, p->sees)) return NULL;
    const int at = table_find_column(t, col->name);
    const Column *mine = stored_column(p, p->sub, e), *theirs = at < 0 ? NULL : &t->cols[at];
    if (!alike(mine, theirs)) return NULL;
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
    s->partner = true;
    Expr *in = arena_alloc(p->a, sizeof *in);
    *in = (Expr){.kind = EX_IN, .off = col->off, .end = col->end, .a = fold_copy(p->db, p->a, e, true), .sub = s, .in = arena_alloc(p->a, sizeof *in->in)};
    return s->cols[0].e && in->a ? in : NULL;
}

static int collation(const Push *p, const Select *core, int at) { return result_coll(p, core, shown_at(p, core, at)); }

/* The columns of the compound that x names become p->sub's own expressions,
 * under the collation of the first core's; *other: one compares otherwise
 * there than as a column of the compound. False: not all of x can go in. */
static bool to_core(const Push *p, Expr *x, bool *other) {
    if (!x) return true;
    if (x->kind == EX_COLUMN) {
        const Expr *e = column_named(p, x);
        bool plain;
        Expr *own = e && moves_in(p, e) && !e->win ? fold_as_column(p->a, fold_copy(p->db, p->a, e, true)) : NULL;
        if (!own) return false;
        *other = *other || !kept_alike(p, x, &plain);
        const int at = place_of(p, x->name), coll = collation(p, p->head, at);
        const uint32_t off = x->off, end = x->end;
        if (coll == collation(p, p->sub, at)) *x = *own;
        else *x = (Expr){.kind = EX_COLLATE, .a = own, .coll = coll, .as_col = true};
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
    if (!s || p->sets || s->nfrom != 1 || s->ncols != 1 || s->where || s->compound || s->values || s->ngroup || s->having || s->limit || s->nctes || s->cols[0].e->kind != EX_COLUMN) return NULL;
    const FromItem *of = &s->from[0];
    const Table *own = item_table(p->db, of, p->db->ctes.len);
    if (!own || table_find_column(own, s->cols[0].e->name) < 0) return NULL;
    Select *q = arena_alloc(p->a, sizeof *q);
    *q = (Select){.off = s->off, .ncols = 1, .nfrom = 1, .cols = arena_alloc(p->a, sizeof *q->cols), .from = arena_alloc(p->a, sizeof *q->from)};
    q->cols[0] = (ResultCol){fold_copy(p->db, p->a, s->cols[0].e, true), NULL, s->cols[0].text};
    q->from[0] = (FromItem){.name = of->name, .off = of->off, .schema = of->schema, .stored = of->stored, .alias = of->alias, .join = JOIN_INNER, .real = true};
    Expr *in = arena_alloc(p->a, sizeof *in);
    *in = (Expr){.kind = EX_IN, .off = t->off, .end = t->end, .negated = t->negated, .a = fold_copy(p->db, p->a, t->a, true), .sub = q, .in = arena_alloc(p->a, sizeof *in->in)};
    return q->cols[0].e && in->a ? in : NULL;
}

/* A condition on columns that compare otherwise in some core (*other): each
 * core tests it as its own column compares, and the query as the whole
 * compound's does; in SQLite, too, a row has to pass both. Or one that is no
 * comparison with constants. */
static bool in_cores(Push *p, const Expr *t, bool *other) {
    if (p->filled || (p->sets && !binary(p))) return false;
    if (p->sets && !expr_compares(t) && parts_rows(p, t)) return false;
    Expr *c = t->sub ? in_column(p, t) : fold_copy(p->db, p->a, t, true);
    if (!c || !to_core(p, c, other) || (!*other && one_column(t))) return false;
    add(p, c);
    return true;
}

/* The columns of the subquery that x names become its expressions; one: equal
 * values are one there (groups, partitions, DISTINCT), so x must be the same
 * for all that are equal. False: not all of x can go in. */
static bool to_inside(const Push *p, Expr *x, bool one, bool *any) {
    if (!x) return true;
    if (x->kind == EX_COLUMN) {
        const Expr *e = column_named(p, x);
        const Column *k = e && one ? stored_column(p, p->sub, e) : NULL;
        if (!e || e->win || !moves_in(p, e) || (one && (!k || k->no_aff || k->aff == AFF_NONE || k->coll))) return false;
        Expr *own = fold_as_column(p->a, fold_copy(p->db, p->a, e, true));
        if (!own) return false;
        const uint32_t off = x->off, end = x->end;
        *x = *own;
        x->off = off;
        x->end = end;
        *any = true;
        return true;
    }
    if (!to_inside(p, x->a, one, any) || !to_inside(p, x->b, one, any) || !to_inside(p, x->c, one, any)) return false;
    for (int i = 0; i < x->nargs; i++) {
        if (!to_inside(p, x->args[i], one, any)) return false;
    }
    return true;
}

/* Another condition on columns of the subquery alone: c > 2 OR c = 0. */
static bool as_a_whole(Push *p, const Expr *t) {
    const Select *q = p->sub;
    if (p->head || p->filled || t->sub) return false;
    bool one = q->ngroup || q->distinct, any = false;
    for (int i = 0; i < q->ncols && !one; i++) one = has_window(q->cols[i].e);
    if (expr_compares(t) && !expr_has_kind(t, EX_COLLATE)) one = false;
    Expr *c = fold_copy(p->db, p->a, t, true);
    if (!c || !to_inside(p, c, one, &any) || !any) return false;
    add(p, c);
    return true;
}

/* t, a comparison of the column at *at (one_column) with constants, for e, a
 * result of the subquery, instead; NULL: something in it cannot be moved. */
static Expr *moved(const Push *p, const Expr *t, Expr *const *at, const Expr *e, bool into_having) {
    Expr *c = arena_alloc(p->a, sizeof *c);
    *c = *t;
    if (t->in) c->in = arena_alloc(p->a, sizeof *c->in);
    Expr *const *from[3] = {&t->a, &t->b, &t->c};
    Expr **to[3] = {&c->a, &c->b, &c->c};
    for (int i = 0; i < 3; i++) {
        if (!*from[i]) continue;
        *to[i] = from[i] == at && into_having ? ast_copy_expr(p->a, e, NULL, NULL) : fold_copy(p->db, p->a, from[i] == at ? e : *from[i], from[i] == at);
        if (from[i] == at) *to[i] = fold_as_column(p->a, *to[i]);
        if (!*to[i]) return NULL;
    }
    if (t->nargs) c->args = arena_alloc(p->a, sizeof(Expr *) * (size_t)t->nargs);
    for (int i = 0; i < t->nargs; i++) {
        if (!(c->args[i] = fold_copy(p->db, p->a, t->args[i], false))) return NULL;
    }
    return c;
}

/* x.customer = c.id, and the reading query's conditions w on c.id (col), the
 * comparisons with constants: they hold for x.customer, column e, too. */
static void carried(Push *p, const Expr *w, const Expr *col, const Expr *e, bool as_text) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        carried(p, w->a, col, e, as_text);
        carried(p, w->b, col, e, as_text);
        return;
    }
    Expr *const *at = one_column(w);
    if (!at || !same_name(*at, col) || (w->kind == EX_LIKE && !as_text)) return;
    Expr *c = moved(p, w, at, e, false);
    if (c) add(p, c);
}

/* … all of them, and the few values that c.id can have. */
static void through(Push *p, const Expr *e, const Expr *col) {
    if (e->win || !moves_in(p, e)) return;
    const Column *mine = stored_column(p, p->sub, e), *theirs = other_column(p, col);
    if (alike(mine, theirs)) {
        const bool as_text = mine->aff == theirs->aff; /* (5 and 5.0 are equal, their texts are not) */
        carried(p, p->by->where, col, e, as_text);
        for (int k = 0; k < p->by->nfrom; k++) {
            const FromItem *o = &p->by->from[k];
            if (o->on && (o->join == JOIN_INNER || o->join == JOIN_CROSS)) carried(p, o->on, col, e, as_text);
        }
    }
    Expr *in = partners(p, e, col);
    if (in) add(p, in);
}

/* t is such a list of values for a column of the subquery: a copy goes on. */
static void go_on(Push *p, const Expr *t) {
    const Expr *e = column_named(p, t->a);
    const Select *s = t->sub;
    if (!e || e->win || !moves_in(p, e) || !alike(stored_column(p, p->sub, e), stored_column(p, s, s->cols[0].e))) return;
    Select *q = arena_alloc(p->a, sizeof *q);
    *q = *s;
    q->cols = arena_alloc(p->a, sizeof *q->cols);
    q->cols[0] = (ResultCol){fold_copy(p->db, p->a, s->cols[0].e, true), NULL, s->cols[0].text};
    q->from = arena_alloc(p->a, sizeof *q->from);
    q->from[0] = s->from[0];
    q->where = fold_copy(p->db, p->a, s->where, true);
    Expr *in = arena_alloc(p->a, sizeof *in);
    *in = (Expr){.kind = EX_IN, .off = t->off, .end = t->end, .a = fold_copy(p->db, p->a, e, true), .sub = q, .in = arena_alloc(p->a, sizeof *in->in)};
    if (q->cols[0].e && q->where && in->a) add(p, in);
}

/* One term of the reading query's conditions. */
static void term(Push *p, const Expr *t) {
    if (t->kind == EX_BINARY && t->op == OP_AND) {
        term(p, t->a);
        term(p, t->b);
        return;
    }
    if (t->kind == EX_IN && t->sub && t->sub->partner) {
        p->all = false;
        go_on(p, t);
        return;
    }
    bool other = false;
    if (p->head && in_cores(p, t, &other)) {
        if (other) p->all = false;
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
            if (e) through(p, e, other);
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
        const bool in = !at && as_a_whole(p, t);
        p->all = p->all && in;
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
    if ((!in && !on_groups(p, e)) || parts_equals(p, t, e)) {
        p->all = false;
        return;
    }
    Expr *c = moved(p, t, at, e, !in);
    if (!c) {
        p->all = false;
        return;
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
        if (e->kind != EX_COLUMN || e->star || (e->table && !same(item_called(p->it), e->table)) || !kept_alike(p, e, &plain) || !plain) return;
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
    if (!c || c->kind != EX_COLUMN || c->star || (c->table && !same(item_called(p->it), c->table)) || result_column(p, c->name) != p->sub->rn) return false;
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
    if (e->kind != EX_COLUMN || e->star || (e->table && !same(item_called(p->it), e->table))) return;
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

void push_into(EvalCtx *ctx, const FromItem *it, Select *sub, const char *const *names, int nnames, size_t sees) {
    const Select *s = ctx->sel;
    if (!s || !sub || sub->pushed || sub->ran || sub->nested || name_probe) return;
    sub->pushed = true;
    Push p = {.db = ctx->db, .a = ctx->arena, .by = s, .it = it, .sub = sub, .names = names, .nnames = nnames, .sees = sees, .all = true, .sure = true};
    if (sub->compound && sub->nctes) return; /* (its cores' tables may be those) */
    query_cols(ctx->db, ctx->arena, sub, sees, &p.shown);
    /* (which rows of a small one come first: access_in_line) */
    const bool cut = !ctx->parent || !s->where || query_reads_large(ctx->db, ctx->arena, sub, sees);
    if (!sub->compound) {
        conditions(&p);
        lead_too(&p);
        if (cut && (!s->where || p.sure)) limit_too(&p, false);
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
    if (!cut || (s->where && !p.all)) return;
    limit_too(&p, s->norder > 0);
}
