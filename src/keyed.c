/* SELECT columns FROM table WHERE <rowid or INTEGER PRIMARY KEY> = integer:
 * the statement most programs send most often. It names one row, so it is
 * answered here, without a scan, an evaluation context or bound
 * expressions. And SELECT count(*) FROM table: the number is known, also
 * when the rows are still in the file. Everything else, every error and every name that does not
 * resolve in the plainest way goes the general way (select.c). */
#include "colindex.h"
#include "exec_int.h"
#include "store.h"

#include <string.h>

/* A plain reference to one of t's columns: its number, else -1. */
static int plain_column(const Expr *e, const Table *t, const char *as) {
    if (e->kind != EX_COLUMN) return -1;
    if (e->table && ascii_casecmp_n(e->table, strlen(e->table), as, strlen(as)) != 0) return -1;
    return table_find_column(t, e->name);
}

static bool count_all(Db *db, const Select *s, Output *out) {
    const ResultCol *rc = &s->cols[0];
    const Expr *e = rc->e;
    if (s->ncols != 1 || e->kind != EX_FUNC || !e->star_arg || e->nargs || e->win || e->distinct ||
        ascii_casecmp_n(e->name, strlen(e->name), "count", 5) != 0) {
        return false;
    }
    Table *t = catalog_find(&db->catalog, s->from[0].name);
    if (!t || t->fts || t->view_sql) return false;
    const char *name = rc->alias ? rc->alias : rc->text;
    Value n = v_int((int64_t)store_count(db, t));
    out_begin_rows(out, 1, &name);
    out_row(out, &n);
    out_end_rows(out);
    return true;
}

bool keyed_select(Db *db, const Stmt *st, Output *out) {
    if (st->kind != ST_SELECT || st->explain || st->nctes) return false;
    const Select *s = st->select;
    const Expr *w = s->where;
    if (s->nfrom != 1 || s->next || s->compound || s->nctes || s->ngroup || s->having || s->nwin || s->nvalues ||
        s->distinct || s->norder || s->limit || s->offset) {
        return false;
    }
    const FromItem *f = &s->from[0];
    if (!f->name || f->schema || f->is_func || f->sub || f->on || f->nusing || f->indexed_by) return false;
    if (!w) return count_all(db, s, out);
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    const Expr *c = w->a, *k = w->b;
    if (c->kind == EX_LITERAL) c = w->b, k = w->a;
    if (c->kind != EX_COLUMN || k->kind != EX_LITERAL || k->lit.type != VT_INT) return false;
    Table *t = catalog_find(&db->catalog, f->name);
    if (!t || t->fts || t->view_sql || (db->pager && !store_table_ready(t))) return false;
    const char *as = f->alias ? f->alias : f->name;
    int kc = plain_column(c, t, as);
    bool mine = !c->table || ascii_casecmp_n(c->table, strlen(c->table), as, strlen(as)) == 0;
    if (kc >= 0 ? kc != t->ipk : !mine || !names_rowid(t, c->name)) return false;
    enum { MAX = 64 };
    const char *names[MAX];
    int cols[MAX], n = 0;
    for (int i = 0; i < s->ncols; i++) {
        const ResultCol *rc = &s->cols[i];
        if (rc->e->kind == EX_STAR && !rc->e->table) {
            if (n + t->ncols > MAX) return false;
            for (int j = 0; j < t->ncols; j++, n++) cols[n] = j, names[n] = t->cols[j].name;
            continue;
        }
        int j = plain_column(rc->e, t, as);
        if (j < 0 || n == MAX) return false;
        cols[n] = j;
        names[n++] = rc->alias ? rc->alias : t->cols[j].name;
    }
    size_t from, to;
    if (!colidx_rowid_span(t, &k->lit, false, &k->lit, false, &from, &to)) return false;
    out_begin_rows(out, n, names);
    if (from < to) {
        const Row *r = t->rows.items[from];
        Value vals[MAX];
        for (int i = 0; i < n; i++) vals[i] = r->vals[cols[i]];
        out_row(out, vals);
    }
    out_end_rows(out);
    return true;
}
