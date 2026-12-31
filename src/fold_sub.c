/* Subqueries in what fold.c moves into another query: a view with
 * (SELECT count(*) FROM comments WHERE post_id = p.id) among its columns.
 * Taken are those that read stored tables, in FROM subqueries, too; the names in them that
 * mean columns of the folded query get their numbers there (Expr.star),
 * those of their own tables stay names. */
#include "aggregate.h"
#include "ast_copy.h"
#include "fold_int.h"
#include "functions.h"
#include "itemcols.h"
#include "parser.h"

#include <string.h>

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* Calls fn for each expression that s has by itself; deep: and for those of
 * its FROM subqueries, for which the queries outside are as far. */
bool fold_each(Select *s, bool deep, bool (*fn)(void *ud, Expr **e), void *ud) {
    for (int i = 0; i < s->ncols; i++) {
        if (s->cols[i].e && !fn(ud, &s->cols[i].e)) return false;
    }
    for (int i = 0; i < s->nfrom; i++) {
        if (s->from[i].on && !fn(ud, &s->from[i].on)) return false;
        if (deep && s->from[i].sub && !fold_each(s->from[i].sub, true, fn, ud)) return false;
    }
    for (int i = 0; i < s->ngroup; i++) {
        if (!fn(ud, &s->group[i])) return false;
    }
    for (int i = 0; i < s->norder; i++) {
        if (!fn(ud, &s->order[i].e)) return false;
    }
    Expr **one[4] = {&s->where, &s->having, &s->limit, &s->offset};
    for (int i = 0; i < 4; i++) {
        if (*one[i] && !fn(ud, one[i])) return false;
    }
    return true;
}

/* … and for those right below e, the sides and arguments. */
bool fold_below(Expr *e, bool (*fn)(void *ud, Expr **e), void *ud) {
    Expr **one[3] = {&e->a, &e->b, &e->c};
    for (int i = 0; i < 3; i++) {
        if (*one[i] && !fn(ud, one[i])) return false;
    }
    for (int i = 0; i < e->nargs; i++) {
        if (!fn(ud, &e->args[i])) return false;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (!fn(ud, &e->agg_order[i].e)) return false;
    }
    return true;
}

/* ---- names ---- */

/* A subquery's tables, and the query around it (NULL: the folded one). */
typedef struct Inner {
    const Select *s;
    const Table **t; /* (NULL: a FROM subquery) */
    const ItemCols *cols; /* SubTaking.as_text: what each shows */
    const struct Inner *out;
} Inner;

typedef struct Naming {
    const SubTaking *t;
    const Inner *in;
    int depth;  /* so many queries out is the folded one */
    bool agg;   /* inside an aggregate's arguments */
} Naming;

/* Does a FROM subquery show a column of that name? */
static bool shows(Db *db, const Select *s, const char *name) {
    for (int i = 0; i < s->ncols; i++) {
        const ResultCol *rc = &s->cols[i];
        if (rc->e->kind != EX_STAR) {
            const char *own = rc->alias ? rc->alias : rc->e->kind == EX_COLUMN ? rc->e->name : rc->text;
            if (own && same(own, name)) return true;
            continue;
        }
        for (int k = 0; k < s->nfrom; k++) {
            const FromItem *it = &s->from[k];
            if (rc->e->table && !same(it->alias ? it->alias : it->sub ? "" : it->name, rc->e->table)) continue;
            if (it->sub ? shows(db, it->sub, name) : table_find_column(catalog_find(&db->catalog, it->name), name) >= 0) return true;
        }
    }
    return false;
}

/* Does e name something of the subquery in? -1: that is not to be said. */
static int own_name(Db *db, const Inner *in, const Expr *e) {
    const Select *s = in->s;
    for (int i = 0; in->cols && i < s->nfrom; i++) {
        const FromItem *it = &s->from[i];
        if (e->table && !same(it->alias ? it->alias : it->sub ? "" : it->name, e->table)) continue;
        for (int c = 0; c < in->cols[i].n; c++) {
            if (same(in->cols[i].names[c], e->name)) return 1;
        }
        if (in->t[i] && names_rowid(in->t[i], e->name)) return 1;
        if (e->table || is_rowid_name(e->name)) return -1;
    }
    for (int i = 0; !in->cols && i < s->nfrom; i++) {
        const FromItem *it = &s->from[i];
        if (e->table && !same(it->alias ? it->alias : it->sub ? "" : it->name, e->table)) continue;
        if (it->sub ? shows(db, it->sub, e->name) : table_find_column(in->t[i], e->name) >= 0 || names_rowid(in->t[i], e->name)) return 1;
        if (e->table || (it->sub && is_rowid_name(e->name))) return -1;
    }
    for (int i = 0; i < s->ncols && !e->table; i++) {
        if (s->cols[i].alias && same(s->cols[i].alias, e->name)) return 1;
    }
    return 0;
}

static bool rename_in(const SubTaking *t, Select *s, const Inner *out, int depth);

static bool name_one(void *ud, Expr **at) {
    const Naming *n = ud;
    Expr *e = *at;
    if (++*n->t->nodes > NODES || e->win) return false;
    if (e->kind == EX_COLUMN) {
        if (e->star) return false;
        for (const Inner *in = n->in; in; in = in->out) {
            const int own = own_name(n->t->db, in, e);
            if (own) return own > 0;
        }
        Expr *c = n->agg ? NULL : n->t->column(n->t->ud, e); /* (the aggregate could be the outer query's) */
        if (!c) return false;
        fold_placed(c, e->off, e->end, n->depth);
        *at = c;
        return true;
    }
    Naming in = *n;
    if (e->kind == EX_FUNC) {
        DbError scratch = {0};
        if (aggregate_kind(e) != AGG_NONE) {
            in.agg = true;
        } else {
            const FuncDef *d = check_function(e, &scratch);
            if (!d || d->nondet || same(e->name, "embed")) return false;
        }
    }
    if (e->kind == EX_MATCH || e->kind == EX_FTS_AUX || !fold_below(e, name_one, &in)) return false;
    return !e->sub || rename_in(n->t, e->sub, n->in, n->depth + 1);
}

/* What `it` of a query as it is written names: the stored table, NULL for a
 * view or a WITH table. False: not to be said, from further in. */
static bool stored_item(const SubTaking *t, FromItem *it, const Table **is) {
    int ctes = 0;
    for (size_t c = 0; c < t->ctes; c++) ctes += same(t->db->ctes.items[c]->name, it->name);
    if (t->stored) it->stored = true;
    if (ctes) return ctes == 1;
    const Table *named = catalog_find(&t->db->catalog, it->name);
    if (!named || named->fts || (it->stored && named->temp)) return false;
    *is = named->view_sql ? NULL : named;
    return true;
}

/* The names in s, a copy, that mean columns of the folded query, `depth`
 * queries out. */
static bool rename_in(const SubTaking *t, Select *s, const Inner *out, int depth) {
    if (depth > LEVELS || s->compound || s->next || s->values || s->nctes || s->nwin || s->nested) return false;
    Inner in = {s, arena_alloc(t->a, sizeof(Table *) * (size_t)(s->nfrom + 1)), NULL, out};
    ItemCols *cols = t->as_text ? arena_alloc(t->a, sizeof *cols * (size_t)(s->nfrom + 1)) : NULL;
    in.cols = cols;
    for (int i = 0; i < s->nfrom; i++) {
        FromItem *it = &s->from[i];
        if (it->is_func || it->natural || it->nusing || it->names || it->schema || it->join == JOIN_RIGHT || it->join == JOIN_FULL) return false;
        if (cols && (!item_cols(t->db, t->a, s, it, t->ctes, &cols[i]) || cols[i].more)) return false;
        if (it->sub) { /* (it sees what is around this query, not the tables beside it) */
            if (!rename_in(t, it->sub, out, depth)) return false;
            continue;
        }
        if (cols && !stored_item(t, it, &in.t[i])) return false;
        if (cols) continue;
        for (size_t c = 0; c < t->ctes && !it->real; c++) {
            if (same(t->db->ctes.items[c]->name, it->name)) return false;
        }
        in.t[i] = catalog_find(&t->db->catalog, it->name);
        if (!in.t[i] || in.t[i]->view_sql || in.t[i]->fts || (it->stored && in.t[i]->temp)) return false;
        it->real = true;
    }
    Naming n = {t, &in, depth, false};
    return fold_each(s, false, name_one, &n);
}

Expr *fold_take_sub(const SubTaking *t, const Expr *e) {
    if (e->kind != EX_SUBQUERY && e->kind != EX_EXISTS && e->kind != EX_IN) return NULL;
    Expr *c = ast_copy_expr(t->a, e, NULL, NULL);
    c->cache = NULL;
    c->konst = false;
    if (!t->column) return c;
    return rename_in(t, c->sub, NULL, 1) ? c : NULL;
}

/* ---- copies ---- */

typedef struct Placing {
    uint32_t off, end;
    int depth, by;
} Placing;

static bool shift_one(void *ud, Expr **at) {
    Expr *e = *at;
    if (e->star && !e->star_out) e->star_src += ((const Placing *)ud)->by;
    if (e->sub) fold_each(e->sub, true, shift_one, ud);
    return fold_below(e, shift_one, ud);
}

void fold_shift(Expr *e, int by) {
    if (e && by) shift_one(&(Placing){.by = by}, &e);
}

static bool place_one(void *ud, Expr **at) {
    Placing *p = ud;
    Expr *e = *at;
    e->off = p->off;
    e->end = p->end;
    if (e->star) e->star_depth = p->depth + e->star_out;
    if (e->sub) {
        p->depth++;
        fold_each(e->sub, true, place_one, p);
        p->depth--;
    }
    return fold_below(e, place_one, p);
}

void fold_placed(Expr *e, uint32_t off, uint32_t end, int depth) {
    if (e) place_one(&(Placing){off, end, depth, 0}, &e);
}

static bool out_one(void *ud, Expr **at) {
    Expr *e = *at;
    if (e->star) e->star_out += *(const int *)ud;
    if (e->sub) fold_each(e->sub, true, out_one, ud);
    return fold_below(e, out_one, ud);
}

void fold_outwards(Expr *e, int depth) { out_one(&depth, &e); }

/* ---- who reads them ---- */

typedef struct Asking {
    const char *table;
    const char **names;
    Expr *const *cols;
    int ncols;
    bool found;
} Asking;

static bool holds_sub(void *ud, Expr **at) {
    bool *found = ud;
    *found = *found || (*at)->sub;
    return !*found && fold_below(*at, holds_sub, ud);
}

bool fold_has_sub(Expr *e) {
    bool found = false;
    holds_sub(&found, &e);
    return found;
}

static bool named(void *ud, Expr **at) {
    Asking *q = ud;
    Expr *e = *at;
    for (int i = 0; i < q->ncols && e->kind == EX_COLUMN && !e->star; i++) {
        if ((e->table && !same(e->table, q->table)) || !same(e->name, q->names[i])) continue;
        q->found = q->found || fold_has_sub(q->cols[i]);
    }
    if (e->sub) fold_each(e->sub, true, named, q);
    return !q->found && fold_below(e, named, q);
}

bool fold_subs_named(const Select *s, Expr *where, const char *table, const char **names, Expr *const *cols, int ncols) {
    Asking q = {table, names, cols, ncols, false};
    if (where) named(&q, &where);
    for (int i = 0; i < s->nfrom && !q.found; i++) {
        Expr *on = s->from[i].on;
        if (on) named(&q, &on);
    }
    return q.found;
}
