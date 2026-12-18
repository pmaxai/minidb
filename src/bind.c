/* Name binding: see exec_int.h. */
#include "exec_int.h"

#include <stdio.h>
#include <string.h>

static bool is_rowid_name(const char *n) {
    size_t len = strlen(n);
    return ascii_casecmp_n(n, len, "rowid", 5) == 0 || ascii_casecmp_n(n, len, "oid", 3) == 0 ||
           ascii_casecmp_n(n, len, "_rowid_", 7) == 0;
}

static bool same_name(const char *a, const char *b) {
    return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0;
}

void column_list_hint(DbError *err, const Table *t) {
    char buf[400];
    size_t o = 0;
    for (int i = 0; i < t->ncols && i < 20 && o < sizeof buf - 64; i++) {
        o += (size_t)snprintf(buf + o, sizeof buf - o, "%s%s", i ? ", " : "", t->cols[i].name);
    }
    buf[o < sizeof buf ? o : sizeof buf - 1] = 0;
    db_error_hint(err, "columns of %s: %s", t->name, buf);
}

/* A name that is not a column may name a result column alias (SQLite
 * allows this in WHERE, GROUP BY and HAVING): the node becomes a copy of
 * the aliased, already bound expression. */
static bool bind_alias(Expr *e, const BindScope *sc) {
    if (e->table) return false;
    for (int i = 0; i < sc->nalias; i++) {
        const char *al = sc->aliases[i].alias;
        if (al && same_name(al, e->name)) {
            *e = *sc->aliases[i].e;
            return true;
        }
    }
    return false;
}

/* Points e at column c (-1 = rowid) of source k. */
static void bind_to(Expr *e, const SourceList *sl, int k, int c) {
    const Source *s = &sl->src[k];
    if (c < 0) {
        e->col = sl->n == 1 ? -1 : s->base + s->t->ncols;
        e->aff = AFF_INTEGER;
        return;
    }
    e->col = sl->n == 1 ? c : s->base + c;
    e->aff = s->t->cols[c].aff;
    e->name = s->t->cols[c].name; /* the table's spelling, as SQLite reports it */
}

/* "ambiguous column name" with the sources that have the column as hint. */
static bool ambiguous(Expr *e, const SourceList *sl, DbError *err) {
    db_error(err, "ambiguous_column", e->off, "ambiguous column name: %s", e->name);
    char buf[300];
    size_t o = 0;
    for (int k = 0; k < sl->n && o < sizeof buf - 80; k++) {
        if (table_find_column(sl->src[k].t, e->name) < 0 && !is_rowid_name(e->name)) continue;
        o += (size_t)snprintf(buf + o, sizeof buf - o, "%s%s.%s", o ? ", " : "", sl->src[k].name, e->name);
    }
    buf[o < sizeof buf ? o : sizeof buf - 1] = 0;
    db_error_hint(err, "qualify the name: %s", buf);
    return false;
}

static bool bind_column(Expr *e, const BindScope *sc, DbError *err) {
    const SourceList *sl = sc->sl;
    int n = sl ? sl->n : 0;
    if (e->table) {
        for (int k = 0; k < n; k++) {
            const Source *s = &sl->src[k];
            if (!same_name(s->name, e->table)) continue;
            int c = table_find_column(s->t, e->name);
            if (c < 0 && !is_rowid_name(e->name)) {
                db_error(err, "no_such_column", e->off, "no such column: %s.%s", e->table, e->name);
                column_list_hint(err, s->t);
                return false;
            }
            bind_to(e, sl, k, c);
            return true;
        }
        return db_error(err, "no_such_column", e->off, "no such column: %s.%s", e->table, e->name);
    }
    int hit_k = -1, hit_c = -1;
    for (int k = 0; k < n; k++) {
        const Source *s = &sl->src[k];
        int c = table_find_column(s->t, e->name);
        if (c < 0 || (s->hidden && s->hidden[c])) continue;
        if (hit_k >= 0) return ambiguous(e, sl, err);
        hit_k = k;
        hit_c = c;
    }
    if (hit_k >= 0) {
        bind_to(e, sl, hit_k, hit_c);
        return true;
    }
    if (n >= 1 && is_rowid_name(e->name)) {
        if (n > 1) return ambiguous(e, sl, err);
        bind_to(e, sl, 0, -1);
        return true;
    }
    if (bind_alias(e, sc)) return true;
    db_error(err, "no_such_column", e->off, "no such column: %s", e->name);
    if (n == 1) column_list_hint(err, sl->src[0].t);
    return false;
}

bool bind_expr(Expr *e, const SourceList *sl, DbError *err) {
    BindScope sc = {sl, NULL, 0};
    return bind_scoped(e, &sc, err);
}

bool bind_scoped(Expr *e, const BindScope *sc, DbError *err) {
    if (!e) return true;
    if (e->kind == EX_COLUMN) return bind_column(e, sc, err);
    if (e->kind == EX_STAR) return db_error(err, "syntax_error", e->off, "near \"*\": syntax error");
    if (e->kind == EX_LITERAL) return true;
    if (!bind_scoped(e->a, sc, err) || !bind_scoped(e->b, sc, err) || !bind_scoped(e->c, sc, err)) {
        return false;
    }
    for (int i = 0; i < e->nargs; i++) {
        if (!bind_scoped(e->args[i], sc, err)) return false;
    }
    return true;
}
