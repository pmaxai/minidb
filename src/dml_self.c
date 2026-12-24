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
#include "rownotes.h"
#include "rows.h"

#include <string.h>

static bool select_reads(const Select *s, const Table *t, const bool *changed);

static bool expr_reads(const Expr *e, const Table *t, const bool *changed) {
    if (!e) return false;
    if (e->sub && select_reads(e->sub, t, changed)) return true;
    if (expr_reads(e->a, t, changed) || expr_reads(e->b, t, changed) || expr_reads(e->c, t, changed)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (expr_reads(e->args[i], t, changed)) return true;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (expr_reads(e->agg_order[i].e, t, changed)) return true;
    }
    return false;
}

/* Is a column of t that changes named in s (bound: FromItem.used)? What is
 * not sure counts as read. */
static bool select_reads(const Select *s, const Table *t, const bool *changed) {
    for (; s; s = s->next) {
        if (s->nctes || (s->compound && select_reads(s->compound, t, changed))) return true;
        for (int i = 0; i < s->nfrom; i++) {
            const FromItem *it = &s->from[i];
            /* (views and subqueries that were not folded into s, and depend on
             * no row, are read once, before the first row changes) */
            if (it->sub && it->sub->correlated && select_reads(it->sub, t, changed)) return true;
            const bool own = !it->sub && !it->is_func && it->name && ascii_casecmp_n(it->name, strlen(it->name), t->name, strlen(t->name)) == 0;
            if (own && !it->used) return true;
            for (int c = 0; own && c < t->ncols; c++) {
                if (it->used[c] && changed[c]) return true;
            }
            for (int k = 0; k < it->nargs; k++) {
                if (expr_reads(it->args[k], t, changed)) return true;
            }
            if (expr_reads(it->on, t, changed)) return true;
        }
        for (int i = 0; i < s->ncols; i++) {
            if (expr_reads(s->cols[i].e, t, changed)) return true;
        }
        if (expr_reads(s->where, t, changed) || expr_reads(s->having, t, changed)) return true;
        for (int i = 0; i < s->ngroup; i++) {
            if (expr_reads(s->group[i], t, changed)) return true;
        }
        for (int i = 0; i < s->norder; i++) {
            if (expr_reads(s->order[i].e, t, changed)) return true;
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
    for (int i = 0; i < u->n; i++) {
        if (!expr_has_subquery(u->exprs[i])) continue;
        if (!check_unrun(ctx, u->exprs[i])) return false; /* (bound, or an error in it) */
        if (expr_reads(u->exprs[i], t, changed)) return true;
    }
    return false;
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
