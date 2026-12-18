/* Name binding: see exec_int.h. */
#include "exec_int.h"

#include <stdio.h>
#include <string.h>

static bool is_rowid_name(const char *n) {
    size_t len = strlen(n);
    return ascii_casecmp_n(n, len, "rowid", 5) == 0 || ascii_casecmp_n(n, len, "oid", 3) == 0 ||
           ascii_casecmp_n(n, len, "_rowid_", 7) == 0;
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
        if (al && ascii_casecmp_n(al, strlen(al), e->name, strlen(e->name)) == 0) {
            *e = *sc->aliases[i].e;
            return true;
        }
    }
    return false;
}


/* Resolves column references against table t (may be NULL). */
bool bind_expr(Expr *e, const Table *t, DbError *err) {
    BindScope sc = {t, NULL, 0};
    return bind_scoped(e, &sc, err);
}

bool bind_scoped(Expr *e, const BindScope *sc, DbError *err) {
    const Table *t = sc->t;
    if (!e) return true;
    if (e->kind == EX_COLUMN) {
        if (!t || (e->table && ascii_casecmp_n(e->table, strlen(e->table), t->name, strlen(t->name)))) {
            if (bind_alias(e, sc)) return true;
            if (e->table) {
                return db_error(err, "no_such_column", e->off, "no such column: %s.%s", e->table, e->name);
            }
            return db_error(err, "no_such_column", e->off, "no such column: %s", e->name);
        }
        int c = table_find_column(t, e->name);
        if (c < 0 && is_rowid_name(e->name)) {
            e->col = -1;
            e->aff = AFF_INTEGER;
            return true;
        }
        if (c < 0 && bind_alias(e, sc)) return true;
        if (c < 0) {
            db_error(err, "no_such_column", e->off, "no such column: %s", e->name);
            column_list_hint(err, t);
            return false;
        }
        e->col = c;
        e->aff = t->cols[c].aff;
        return true;
    }
    if (e->kind == EX_COLUMN || e->kind == EX_LITERAL) return true;
    if (!bind_scoped(e->a, sc, err) || !bind_scoped(e->b, sc, err) || !bind_scoped(e->c, sc, err)) {
        return false;
    }
    for (int i = 0; i < e->nargs; i++) {
        if (!bind_scoped(e->args[i], sc, err)) return false;
    }
    return true;
}
