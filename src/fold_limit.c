/* A LIMIT without an ORDER BY in a subquery, view or WITH table that SQLite
 * takes out of it, so that it counts the rows of the query around it, once
 * that has sorted them (fold_int.h). */
#include "aggregate.h"
#include "astwalk.h"
#include "fold_int.h"
#include "select_int.h"

#include <string.h>

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

static bool aggregates(const Select *q) {
    for (int i = 0; i < q->ncols; i++) {
        if (agg_find(q->cols[i].e)) return true;
    }
    for (int i = 0; i < q->norder; i++) {
        if (agg_find(q->order[i].e)) return true;
    }
    return q->ngroup || q->having;
}

/* The names in q's FROM mean the same in s (q was found with `scope` WITH
 * tables in sight). */
bool fold_same_names(const Db *db, const Select *q, size_t scope) {
    for (size_t i = scope; i < db->ctes.len; i++) {
        if (select_reads_table(q, ((const Cte *)db->ctes.items[i])->name)) return false;
    }
    return true;
}

/* What was found as n, now with the query sub instead, as a FROM item. */
FromItem *fold_read_as(Fold *f, const FromItem *it, const Named *n, Select *sub) {
    FromItem *as = arena_alloc(f->a, sizeof *as);
    *as = *it;
    as->sub = sub;
    if (!as->alias) as->alias = it->name;
    if (n->cols) {
        Cte *names = arena_alloc(f->a, sizeof *names);
        *names = (Cte){.name = as->alias ? as->alias : "", .cols = n->cols, .ncols = n->ncols};
        as->names = names;
    }
    return as;
}

/* Does q pass rows on one by one: no DISTINCT, groups, windows? */
static bool one_by_one(const Select *q) {
    if (q->distinct || q->values || q->nested || q->nwin || !q->nfrom || aggregates(q)) return false;
    ExprList wins = {0};
    for (int i = 0; i < q->ncols; i++) window_calls(q->cols[i].e, &wins);
    const bool none = !wins.len;
    vec_free(&wins);
    return none;
}

enum { NOT_KNOWN = -2 };

/* The affinity of the FROM item's column number *pos (name NULL; it has fewer:
 * *pos is less by those it has then, else -1) or called name: -1: none. */
static int select_affinity(Fold *f, const Select *q, size_t scope, int pos, const char *name, int level);
static int item_affinity(Fold *f, const FromItem *it, size_t scope, int *pos, const char *name, int level) {
    Named n;
    if (!fold_named(f, it, scope, &n)) return NOT_KNOWN;
    int c = name ? -1 : *pos;
    if (n.t) {
        if (name) c = table_find_column(n.t, name);
        if (!name && c >= n.t->ncols) {
            *pos -= n.t->ncols;
            return NOT_KNOWN;
        }
        *pos = -1;
        return c < 0 ? NOT_KNOWN : n.t->cols[c].no_aff ? -1 : (int)n.t->cols[c].aff;
    }
    *pos = -1;
    for (int i = 0; name && i < n.ncols; i++) {
        if (same(n.cols[i], name)) c = i;
    }
    return n.q->compound || (n.ncols && c < 0) ? NOT_KNOWN : select_affinity(f, n.q, n.scope, c, name, level + 1);
}

/* … of the result of q. */
static int select_affinity(Fold *f, const Select *q, size_t scope, int pos, const char *name, int level) {
    if (level > LEVELS || q->values) return NOT_KNOWN;
    const Expr *e = NULL;
    for (int i = 0; i < q->ncols && !e; i++) {
        const ResultCol *rc = &q->cols[i];
        if (rc->e->kind == EX_STAR) {
            if (pos < 0 || rc->e->table) return NOT_KNOWN;
            for (int k = 0; k < q->nfrom; k++) {
                if (q->from[k].natural || q->from[k].nusing) return NOT_KNOWN;
                const int aff = item_affinity(f, &q->from[k], scope, &pos, NULL, level);
                if (pos < 0 || (q->from[k].sub && aff == NOT_KNOWN)) return aff;
            }
        } else if (pos >= 0 ? pos-- == 0 : name && same(rc->alias ? rc->alias : rc->e->kind == EX_COLUMN ? rc->e->name : "", name)) {
            e = rc->e;
        }
    }
    while (e && e->kind == EX_COLLATE) e = e->a;
    if (!e || e->kind == EX_SUBQUERY) return NOT_KNOWN;
    if (e->kind == EX_CAST) return e->cast_aff;
    if (e->kind != EX_COLUMN) return -1;
    for (int k = 0; k < q->nfrom; k++) {
        const FromItem *it = &q->from[k];
        const char *called = it->alias ? it->alias : it->name;
        if (e->table && !(called && same(called, e->table))) continue;
        int none = 0;
        const int aff = item_affinity(f, it, scope, &none, e->name, level);
        if (aff != NOT_KNOWN || e->table) return aff;
    }
    return NOT_KNOWN;
}

/* Do the cores from c on give their columns the same affinities? (SQLite
 * merges no others with the query around them.) */
static bool same_affinities(Fold *f, const Select *c, size_t scope) {
    for (int i = 0;; i++) {
        int all = NOT_KNOWN;
        bool any = false;
        for (const Select *x = c; x; x = x->next) {
            const bool more = i < x->ncols || (x->ncols && x->cols[x->ncols - 1].e->kind == EX_STAR && i < 64);
            const int aff = more ? select_affinity(f, x, scope, i, NULL, 0) : NOT_KNOWN;
            any = any || more;
            if (aff == NOT_KNOWN) continue;
            if (all != NOT_KNOWN && aff != all) return false;
            all = aff;
        }
        if (!any) return true;
    }
}

/* q without the LIMIT that it, or the one thing it passes on as it is, has
 * without an ORDER BY; NULL: there is none. (An ORDER BY above it decides
 * nothing: fold_idle_order.) *several: it was one of a UNION ALL. */
static Select *without_limit(Fold *f, const Select *q, size_t scope, int level, Expr **limit, bool *several) {
    if (q->offset || (q->norder && q->limit) || level > LEVELS) return NULL;
    if (q->compound && !q->limit) return NULL;
    for (const Select *c = q->compound; c; c = c->next) {
        if (!one_by_one(c) || (c->next && c->next_op != CO_UNION_ALL)) return NULL;
        *several = true;
    }
    if (q->compound && !same_affinities(f, q->compound, scope)) return NULL;
    if (!q->compound && !one_by_one(q)) return NULL;
    Select *all = arena_alloc(f->a, sizeof *all);
    *all = *q;
    all->norder = 0;
    if (q->limit) {
        *limit = q->limit;
        all->limit = NULL;
        return all;
    }
    Named n;
    if (q->nfrom != 1 || q->where || !fold_named(f, &q->from[0], scope, &n) || !n.q || (!q->from[0].sub && !fold_same_names(f->db, n.q, n.scope))) return NULL;
    Select *below = q->nctes ? NULL : without_limit(f, n.q, n.scope, level + 1, limit, several);
    if (!below) return NULL;
    all->from = fold_read_as(f, &q->from[0], &n, below);
    return all;
}

/* Is ORDER BY's term e a result column of s, for SQLite? */
static bool in_result(const Select *s, const Expr *e) {
    const Expr *x = e;
    int64_t num;
    while (x->kind == EX_COLLATE) x = x->a;
    if (term_number(x, &num)) return true;
    for (int i = 0; i < s->ncols; i++) {
        const ResultCol *rc = &s->cols[i];
        if (rc->e->kind == EX_STAR ? e->kind == EX_COLUMN : expr_alike(e, rc->e) || (rc->alias && x->kind == EX_COLUMN && !x->table && same(rc->alias, x->name))) return true;
    }
    return false;
}

/* The one thing s reads is a query with a LIMIT, but no ORDER BY, and s sorts
 * its rows (SELECT * FROM (SELECT v FROM t LIMIT 3) ORDER BY v): in SQLite,
 * which merges the two, the LIMIT counts the sorted rows then: the three
 * smallest of all. The same where a window function sorts them. Without either
 * it is a matter of which rows are the first ones: those of an index that has
 * the columns of s, if not all of the query. *q becomes the query without its
 * LIMIT, *limit that; false: not so. */
bool fold_limit_out(Fold *f, Select *s, Named *n, Expr **limit) {
    const FromItem *it = &s->from[0];
    if (s->nfrom != 1 || s->where || !fold_named(f, it, f->db->ctes.len, n) || !n->q) return false;
    const Select *q = n->q;
    if (aggregates(s)) return false;
    ExprList wins = {0};
    for (int i = 0; i < s->ncols; i++) window_calls(s->cols[i].e, &wins);
    for (int i = 0; i < s->norder; i++) window_calls(s->order[i].e, &wins);
    bool ok = wins.len || (!s->core && !s->limit && !s->offset && !s->distinct && !s->one_row);
    for (size_t i = 0; i < wins.len && ok; i++) {
        const char *name = wins.items[i]->win->ref;
        if (name) { /* OVER w: a call with what w is */
            Expr *as = arena_alloc(f->a, sizeof *as);
            *as = *wins.items[i];
            for (int j = 0; j < s->nwin; j++) {
                if (same(s->win_names[j], name)) as->win = s->win_specs[j];
            }
            wins.items[i] = as;
        }
        ok = !wins.items[i]->win->ref && !wins.items[i]->win->base;
    }
    const WindowSpec *w = ok && wins.len ? window_first(&wins) : NULL;
    vec_free(&wins);
    if (!ok || (w && !(w->npart + w->norder))) return false;
    bool several = false;
    Select *all = without_limit(f, q, n->scope, 0, limit, &several);
    if (!all) return false;
    const int terms = w ? w->npart + w->norder : s->norder;
    const OrderTerm *by = w ? window_terms(w, f->a) : s->order;
    for (int i = 0; i < terms && several; i++) { /* (SQLite: only columns, then) */
        const Expr *e = by[i].e;
        while (w && e->kind == EX_COLLATE) e = e->a;
        if (w ? e->kind != EX_COLUMN : !in_result(s, e)) return false;
    }
    n->q = all;
    if (!w) return true;
    /* its rows in the window's order, the first ones: a query of their own */
    if (!it->sub && !fold_same_names(f->db, q, n->scope)) return false;
    Select *some = arena_alloc(f->a, sizeof *some);
    some->off = q->off;
    some->ncols = 1;
    some->cols = arena_alloc(f->a, sizeof *some->cols);
    some->cols[0].e = arena_alloc(f->a, sizeof(Expr));
    some->cols[0].e->kind = EX_STAR;
    some->nfrom = 1;
    some->from = fold_read_as(f, it, n, all);
    some->order = arena_alloc(f->a, sizeof *some->order * (size_t)terms);
    some->norder = terms;
    for (int i = 0; i < terms; i++) {
        some->order[i] = by[i];
        if (!(some->order[i].e = fold_copy(f->db, f->a, by[i].e, true))) return false;
        fold_no_number(some->order[i].e);
    }
    some->limit = *limit;
    n->q = some;
    return true;
}

/* Does e call a function, or a subquery? */
static bool calls(const Expr *e) {
    if (!e) return false;
    if (e->sub || e->kind == EX_FUNC || e->kind == EX_LIKE || e->kind == EX_MATCH || e->kind == EX_FTS_AUX || e->op == OP_PTR || e->op == OP_PTR2) return true;
    if (calls(e->a) || calls(e->b) || calls(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (calls(e->args[i])) return true;
    }
    return false;
}

/* The one thing s reads is a query with ORDER BY and LIMIT, and s passes its
 * rows on as they come: both are those of s in SQLite, which merges the two
 * (what s does not read may then decide which index is walked, and so which of
 * equal rows come first), unless s calls functions, which are to run for the
 * first rows only. As fold_limit_out. */
bool fold_first_out(Fold *f, const Select *s, Named *n, Expr **limit) {
    if (s->nfrom != 1 || s->where || s->norder || s->limit || s->offset || s->one_row || s->core || !one_by_one(s)) return false;
    if (!fold_named(f, &s->from[0], f->db->ctes.len, n) || !n->q || n->q->compound || !n->q->norder || !n->q->limit || n->q->offset || !one_by_one(n->q)) return false;
    for (int i = 0; i < s->ncols; i++) {
        if (calls(s->cols[i].e)) return false;
    }
    Select *all = arena_alloc(f->a, sizeof *all);
    *all = *n->q;
    *limit = all->limit;
    all->limit = NULL;
    n->q = all;
    return true;
}

/* Collects the columns that s names (of the one thing it reads); false: * or a subquery. */
static bool named_one(void *ud, Expr **at) {
    ExprList *cols = ud;
    if ((*at)->sub || (*at)->kind == EX_STAR) return false;
    if ((*at)->kind != EX_COLUMN) return fold_below(*at, named_one, ud);
    for (size_t i = 0; i < cols->len; i++) {
        if (same(cols->items[i]->name, (*at)->name)) return true;
    }
    if (same((*at)->name, "rowid") || same((*at)->name, "oid") || same((*at)->name, "_rowid_")) return false;
    vec_push(cols, *at);
    return true;
}

/* s has windows of all rows, OVER (), and reads the first rows of a query: in
 * SQLite a query of its own reads the columns that s names, and is merged with
 * that one, by the two above. */
bool fold_window_reads(Fold *f, Select *s) {
    FromItem *it = &s->from[0];
    Named n;
    if (s->nfrom != 1 || s->where || aggregates(s) || !fold_named(f, it, f->db->ctes.len, &n) || !n.q || !n.q->limit) return false;
    ExprList wins = {0}, cols = {0};
    for (int i = 0; i < s->ncols; i++) window_calls(s->cols[i].e, &wins);
    bool ok = wins.len > 0;
    for (size_t i = 0; i < wins.len; i++) {
        const WindowSpec *w = wins.items[i]->win;
        ok = ok && !w->ref && !w->base && !w->npart && !w->norder;
    }
    vec_free(&wins);
    for (int i = 0; i < s->ncols && ok; i++) ok = named_one(&cols, &s->cols[i].e);
    for (int i = 0; i < s->norder && ok; i++) {
        const size_t had = cols.len;
        ok = named_one(&cols, &s->order[i].e);
        for (size_t k = had; k < cols.len && ok; k++) { /* (the name of a result?) */
            for (int j = 0; j < s->ncols && ok; j++) ok = !(s->cols[j].alias && same(s->cols[j].alias, cols.items[k]->name));
        }
    }
    if (ok && cols.len) {
        Select *some = arena_alloc(f->a, sizeof *some);
        some->off = n.q->off;
        some->ncols = (int)cols.len;
        some->cols = arena_alloc(f->a, sizeof *some->cols * cols.len);
        for (size_t i = 0; i < cols.len; i++) some->cols[i] = (ResultCol){.e = fold_copy(f->db, f->a, cols.items[i], true), .alias = cols.items[i]->name};
        some->nfrom = 1;
        some->from = arena_alloc(f->a, sizeof *some->from);
        some->from[0] = *it;
        n.cols = NULL;
        s->from = fold_read_as(f, it, &n, some);
    } else {
        ok = false;
    }
    vec_free(&cols);
    return ok;
}
