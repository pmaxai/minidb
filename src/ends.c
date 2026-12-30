/* SELECT count(*), min(id), max(at) FROM events: each has its value without a
 * look at the rows between the ends: the table knows how many there are, the
 * rowids are in order, and an index has its least and greatest value at its
 * ends. For one such aggregate alone group.c sees that; several become a
 * subquery each,
 *
 *   SELECT (SELECT count(*) FROM events), (SELECT min(id) FROM events), …
 *
 * without FROM: one row, as before. On the syntax tree (fold.c). */
#include "aggregate.h"
#include "ast_copy.h"
#include "colindex.h"
#include "fold_int.h"

#include <string.h>

enum { CALLS = 8 };

typedef struct Ends {
    const Db *db;
    const Table *t;
    const FromItem *it;
    Arena *a;
    Expr **at[CALLS]; /* where the calls stand */
    int n, ends;      /* so many, … of them min() or max() */
} Ends;

/* Does t have the least and greatest values of e, a column, at hand? */
static bool ends_known(const Ends *x, const Expr *e) {
    const Table *t = x->t;
    if (e->kind != EX_COLUMN || e->star || (e->table && ascii_casecmp_n(e->table, strlen(e->table), x->it->alias ? x->it->alias : t->name, strlen(x->it->alias ? x->it->alias : t->name)))) return false;
    const int c = table_find_column(t, e->name);
    if (c < 0 ? names_rowid(t, e->name) : c == t->ipk) return true;
    if (c < 0 || t->cols[c].coll) return false;
    const TableKey *k = colidx_of(t, c);
    return k && (table_cold(t) || (!x->db->hub && colidx_built(t, k)));
}

/* Nothing but such calls, and what is made of them and of constants. */
static bool find(void *ud, Expr **at) {
    Ends *x = ud;
    const Expr *e = *at;
    if (e->sub || e->win || e->kind == EX_COLUMN || e->kind == EX_STAR) return false;
    const AggKind k = aggregate_kind(e);
    if (k == AGG_NONE) return fold_below(*at, find, ud);
    if (x->n == CALLS || e->distinct || e->agg_filter || e->nagg_order) return false;
    if (k == AGG_MIN || k == AGG_MAX) {
        if (!ends_known(x, e->args[0])) return false;
        x->ends++;
    } else if (k != AGG_COUNT_STAR || e->nargs) {
        return false;
    }
    x->at[x->n++] = at;
    return true;
}

void ends_turn(Db *db, Select *s, Arena *a) {
    if (db->plan || db->ctes.len || s->nfrom != 1 || s->where || s->ngroup || s->having || s->distinct || s->norder || s->nctes || s->values || s->compound || s->nested) return;
    const FromItem *it = &s->from[0];
    if (it->sub || it->is_func || it->schema || it->indexed_by || it->on) return;
    const Table *t = catalog_find(&db->catalog, it->name);
    if (!t || t->view_sql || t->fts || t->gen || t->origin || t->part) return;
    if ((db->pager ? (size_t)__atomic_load_n(&t->root_rows, __ATOMIC_RELAXED) : t->rows.len) < LARGE_TABLE_ROWS) return; /* (its rows may be brought up to date by another session now) */
    Ends x = {.db = db, .t = t, .it = it, .a = a};
    if (!fold_each(s, false, find, &x) || x.n < 2 || !x.ends) return;
    for (int i = 0; i < x.n; i++) {
        Expr *call = *x.at[i], *e = arena_alloc(a, sizeof *e);
        Select *q = arena_alloc(a, sizeof *q);
        q->off = s->off;
        q->from = arena_alloc(a, sizeof *q->from);
        *q->from = *it;
        q->nfrom = q->ncols = 1;
        q->cols = arena_alloc(a, sizeof *q->cols);
        q->cols->e = call;
        *e = (Expr){.kind = EX_SUBQUERY, .off = call->off, .end = call->end, .height = call->height + 1, .sub = q};
        *x.at[i] = e;
    }
    s->from = NULL;
    s->nfrom = 0;
}
