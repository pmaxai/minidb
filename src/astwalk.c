/* Questions about a statement's tree: see astwalk.h. */
#include "astwalk.h"

#include <string.h>

#include "util.h"

static bool name_is(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

bool expr_reads_table(const Expr *e, const char *name) {
    if (!e) return false;
    if (e->sub && select_reads_table(e->sub, name)) return true;
    if (expr_reads_table(e->a, name) || expr_reads_table(e->b, name) || expr_reads_table(e->c, name)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (expr_reads_table(e->args[i], name)) return true;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (expr_reads_table(e->agg_order[i].e, name)) return true;
    }
    return false;
}

bool select_reads_table(const Select *s, const char *name) {
    for (; s; s = s->next) {
        if (s->compound && select_reads_table(s->compound, name)) return true;
        bool hidden = false; /* (a WITH of its own has the name) */
        for (int i = 0; i < s->nctes; i++) hidden = hidden || name_is(s->ctes[i].name, name);
        if (hidden) continue;
        for (int i = 0; i < s->nctes; i++) {
            if (select_reads_table(s->ctes[i].sel, name)) return true;
        }
        for (int i = 0; i < s->nfrom; i++) {
            const FromItem *it = &s->from[i];
            if (it->sub ? select_reads_table(it->sub, name) : !it->is_func && !it->schema && it->name && name_is(it->name, name)) {
                return true;
            }
            for (int k = 0; k < it->nargs; k++) {
                if (expr_reads_table(it->args[k], name)) return true;
            }
            if (expr_reads_table(it->on, name)) return true;
        }
        for (int i = 0; i < s->ncols; i++) {
            if (expr_reads_table(s->cols[i].e, name)) return true;
        }
        if (expr_reads_table(s->where, name) || expr_reads_table(s->having, name)) return true;
        for (int i = 0; i < s->ngroup; i++) {
            if (expr_reads_table(s->group[i], name)) return true;
        }
        for (int i = 0; i < s->norder; i++) {
            if (expr_reads_table(s->order[i].e, name)) return true;
        }
        for (int r = 0; r < s->nvalues; r++) {
            for (int c = 0; c < s->values_len; c++) {
                if (expr_reads_table(s->values[r][c], name)) return true;
            }
        }
    }
    return false;
}

bool expr_has_subquery(const Expr *e) {
    if (!e) return false;
    if (e->sub) return true;
    if (expr_has_subquery(e->a) || expr_has_subquery(e->b) || expr_has_subquery(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (expr_has_subquery(e->args[i])) return true;
    }
    return false;
}
