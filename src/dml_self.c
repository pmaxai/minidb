/* An UPDATE whose SET expressions read the table it changes: as in SQLite,
 * a row's new values are computed after the rows before it have changed.
 * update_rows computes all values first, so the changed rows stand in the
 * table meanwhile (stand_in) and the old ones come back before the checks
 * (stand_back). Not needed for a single row, nor when what is read are other
 * columns than those that change (set_reads_changes). */
#include "astwalk.h"
#include "colindex.h"
#include "dml.h"
#include "exec_int.h"
#include "keyidx.h"
#include "narrow_int.h"
#include "parser.h"
#include "rownotes.h"
#include "rows.h"

#include <string.h>

/* What is asked: does it read a column of t that changes? */
typedef struct Reads {
    Db *db;
    Arena *a;
    const Table *t;
    const bool *changed;
} Reads;

/* Does the view called name, or one that it reads, read t? */
static bool view_reads(Db *db, Arena *a, const char *name, const Table *t, int depth) {
    const Table *v = catalog_find(&db->catalog, name);
    if (!v || !v->view_sql) return false;
    DbError scratch = {0};
    const Stmt *st = depth < 20 ? parse_kept(a, v->view_sql, v->temp, &scratch) : NULL;
    if (!st || st->kind != ST_CREATE_VIEW || select_reads_table(st->view->select, t->name)) return true;
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const Table *w = e->value;
        if (w->view_sql && w != v && select_reads_table(st->view->select, w->name) && view_reads(db, a, w->name, t, depth + 1)) return true;
    }
    return false;
}

/* Does e name a column of s's own tables (of item it alone, if it is given)? */
static bool own_column(const Select *s, const FromItem *it, const Expr *e) {
    if (!e || e->konst) return false;
    if (e->sub) return true; /* (it could) */
    if (e->kind == EX_COLUMN && !e->depth) {
        const char *as = !it ? NULL : it->alias ? it->alias : it->name;
        return !it || (e->table ? as && ascii_casecmp_n(e->table, strlen(e->table), as, strlen(as)) == 0 : s->nfrom == 1);
    }
    if (own_column(s, it, e->a) || own_column(s, it, e->b) || own_column(s, it, e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (own_column(s, it, e->args[i])) return true;
    }
    return false;
}

/* w asks for the rows of item it with one value of a column: SQLite makes
 * an automatic index for that, once for all runs (if it knows of them: the
 * rows to change are not found first; and if the column's values are compared
 * as they are). */
static bool looked_up(const Select *s, const FromItem *it, const Expr *w) {
    if (!w || w->kind != EX_BINARY) return false;
    if (w->op == OP_AND) return looked_up(s, it, w->a) || looked_up(s, it, w->b);
    if (w->op != OP_EQ && w->op != OP_IS) return false;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *k = side ? w->a : w->b;
        if (c->kind == EX_COLUMN && own_column(s, it, c) && !own_column(s, NULL, k) && !narrow_converts(k, expr_affinity_of(c))) return true;
    }
    return false;
}

/* Item i of s, a subquery, view or WITH table that is not folded into s, is
 * read anew in every run of s: SQLite's coroutines (its
 * fromClauseTermCanBeCoroutine). Others are stored once for all runs. */
static bool in_step(Db *db, const Select *s, int i) {
    if (s->from[0].join == JOIN_RIGHT || s->from[0].join == JOIN_FULL || (!db->rows_first && looked_up(s, &s->from[i], s->where))) return false;
    for (int k = 1; k < s->nfrom; k++) {
        if (s->from[k].join == JOIN_RIGHT || s->from[k].join == JOIN_FULL) return false;
    }
    for (int k = 0; k < s->nfrom; k++) { /* (the same view twice: stored) */
        if (k != i && !s->from[i].sub && s->from[k].name && !s->from[k].sub && ascii_casecmp_n(s->from[k].name, strlen(s->from[k].name), s->from[i].name, strlen(s->from[i].name)) == 0) return false;
    }
    for (int k = i; k > 0; k--) {
        if (s->from[k].join != JOIN_INNER && !(s->from[k].join == JOIN_CROSS && s->from[k].comma)) return false;
        const FromItem *b = &s->from[k - 1];
        const Table *v = b->sub || b->is_func || !b->name ? NULL : catalog_find(&db->catalog, b->name);
        if (b->sub || (v && v->view_sql && !b->flat && !b->part)) return false;
    }
    return true;
}

bool item_reads_changing(Db *db, const Select *s, const FromItem *it) {
    const Table *t = db->changing;
    if (!t || !s || it < s->from || it >= s->from + s->nfrom || !in_step(db, s, (int)(it - s->from))) return false;
    if (it->sub) return select_reads_table(it->sub, t->name);
    for (size_t i = db->ctes.len; i-- > 0 && it->name;) {
        const Cte *c = db->ctes.items[i];
        if (ascii_casecmp_n(c->name, strlen(c->name), it->name, strlen(it->name)) == 0) return c->reads < 2 && !c->working && !c->busy && !c->stored && select_reads_table(c->sel, t->name);
    }
    return it->name && view_reads(db, &db->stmt_arena, it->name, t, 0);
}

/* again: it runs for each row. */
static bool select_reads(const Reads *r, const Select *s, bool again);

static bool expr_reads(const Reads *r, const Expr *e, bool again) {
    if (!e) return false;
    if (e->sub && select_reads(r, e->sub, again || e->sub->correlated)) return true;
    if (expr_reads(r, e->a, again) || expr_reads(r, e->b, again) || expr_reads(r, e->c, again)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (expr_reads(r, e->args[i], again)) return true;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (expr_reads(r, e->agg_order[i].e, again)) return true;
    }
    return false;
}

/* Is a column of t that changes named in s (bound: FromItem.used)? What is
 * not sure counts as read. */
static bool select_reads(const Reads *r, const Select *s, bool again) {
    const Table *t = r->t;
    for (; s; s = s->next) {
        if (s->nctes || (s->compound && select_reads(r, s->compound, again))) return true;
        for (int i = 0; i < s->nfrom; i++) {
            const FromItem *it = &s->from[i];
            /* (views and subqueries that were not folded into s, and depend on
             * no row, are read once, before the first row changes, or in step
             * with s) */
            if (it->sub && (it->sub->correlated || (again && in_step(r->db, s, i))) && select_reads(r, it->sub, again)) return true;
            if (again && !it->sub && !it->is_func && it->name && !it->flat && !it->part && in_step(r->db, s, i) && view_reads(r->db, r->a, it->name, t, 0)) return true;
            const bool own = !it->sub && !it->is_func && it->name && ascii_casecmp_n(it->name, strlen(it->name), t->name, strlen(t->name)) == 0;
            if (own && !it->used) return true;
            for (int c = 0; own && c < t->ncols; c++) {
                if (it->used[c] && r->changed[c]) return true;
            }
            for (int k = 0; k < it->nargs; k++) {
                if (expr_reads(r, it->args[k], again)) return true;
            }
            if (expr_reads(r, it->on, again)) return true;
        }
        for (int i = 0; i < s->ncols; i++) {
            if (expr_reads(r, s->cols[i].e, again)) return true;
        }
        if (expr_reads(r, s->where, again) || expr_reads(r, s->having, again)) return true;
        for (int i = 0; i < s->ngroup; i++) {
            if (expr_reads(r, s->group[i], again)) return true;
        }
        for (int i = 0; i < s->norder; i++) {
            if (expr_reads(r, s->order[i].e, again)) return true;
        }
    }
    return false;
}

bool set_reads_changes(EvalCtx *ctx, const Update *u, const Table *t, const bool *changed) {
    if (t->fts) return false;
    if (changed[t->ncols] || (t->ipk >= 0 && changed[t->ipk])) { /* (the rowid: it has no place in FromItem.used) */
        for (int i = 0; i < u->n; i++) {
            if (expr_reads_table(u->exprs[i], t->name)) return true;
        }
    }
    const Reads r = {ctx->db, ctx->arena, t, changed};
    for (int i = 0; i < u->n; i++) {
        if (!expr_has_subquery(u->exprs[i])) continue;
        if (!check_unrun(ctx, u->exprs[i])) return false; /* (bound, or an error in it) */
        if (expr_reads(&r, u->exprs[i], false)) return true;
    }
    return false;
}

bool set_reads_rows(Db *db, const Update *u, const Table *t) {
    bool sub = false, views = false;
    for (int i = 0; i < u->n; i++) {
        if (expr_reads_table(u->exprs[i], t->name)) return true;
        sub = sub || expr_has_subquery(u->exprs[i]);
    }
    size_t it = 0;
    const HmEntry *e;
    while (sub && !views && hm_next(&db->catalog.tables, &it, &e)) views = ((const Table *)e->value)->view_sql != NULL;
    return sub && (views || db->ctes.len); /* (one of them may read it) */
}

void stand_in(Table *t, Row **old, const bool *changed, size_t r, Row *fresh) {
    rows_writable(t);
    const uint64_t v = t->version;
    const bool stays = fresh->rowid == t->rows.items[r]->rowid;
    old[r] = t->rows.items[r];
    if (stays) notes_row(t, fresh->rowid);
    t->rows.items[r] = fresh;
    if (!stays) {
        table_touch(t);
        return;
    }
    table_touch_noted(t);
    colidx_changed(t, v, changed, &r, &fresh, 1);
}

void stand_back(Table *t, Row **old, const bool *changed, const size_t *order, size_t n, Arena *a, uint64_t v_start) {
    const uint64_t v = t->version;
    Row **was = arena_alloc(a, sizeof(Row *) * (n + 1));
    size_t *pos = arena_alloc(a, sizeof *pos * (n + 1)), m = 0;
    bool stay = true;
    for (size_t x = 0; x < n; x++) {
        if (old[order[x]]) pos[m] = order[x], was[m++] = old[order[x]];
    }
    for (size_t j = 0; j < m; j++) stay = stay && t->rows.items[pos[j]]->rowid == was[j]->rowid;
    const bool note = stay && m <= NOTES_MOST;
    for (size_t j = 0; j < m; j++) {
        if (note) notes_row(t, was[j]->rowid);
        row_unref(t->rows.items[pos[j]]);
        t->rows.items[pos[j]] = was[j];
    }
    if (note) table_touch_noted(t);
    else if (stay) table_touch_ordered(t);
    else table_touch(t);
    if (stay) colidx_changed(t, v, changed, pos, was, m);
    keys_carry(t, v_start); /* (the same rows as then) */
}
