/* A FROM item that has one row whatever is stored, in a join with a large
 * table:
 *
 *   WITH p AS (SELECT avg(amount) AS a FROM orders)
 *   SELECT day, count(*) FROM orders, p WHERE amount > p.a GROUP BY day
 *
 * is no join: its columns become subqueries, (SELECT a FROM p), which are
 * worked out once and are constants to whatever reads the large table, by an
 * index, copies of its columns or a search. The item leaves FROM. A subquery
 * or view gets a name as a WITH table for that. It has to be certain which
 * names are the item's: all others in the query have known columns, and
 * nothing below brings one of the same name.
 *
 * On the syntax tree, before the query's FROM is folded (fold.c). */
#include "aggregate.h"
#include "ast_copy.h"
#include "astwalk.h"
#include "cold.h"
#include "fold_int.h"
#include "itemcols.h"

#include <stdio.h>
#include <string.h>

enum { DEEP = 8, COLS = 64 }; /* (ITEMS: fold_int.h) */

/* A query below the one at hand, for the names that end there. */
typedef struct Below {
    const Select *q;
    const struct Below *out;
} Below;

typedef struct One {
    Fold *f;
    Select *s;
    int k;             /* the item's place in its FROM */
    const char *called;
    const char *from;  /* the WITH table that it is now */
    ItemCols cols;
    int coll[COLS];
    bool change;       /* false: only looks whether all is well */
    int found;
    bool keyed;        /* it stands for a table whose row s asks for by the key, which says that there is one */
    bool sure;         /* it has a row for certain, not one or none */
    bool total;        /* s gives one row for all: aggregates without GROUP BY, … */
    bool in_agg, in_where; /* … and what is looked at stands in one, or before them */
    const Below *in;
} One;

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* ---- which items ---- */

static bool has_agg(const Select *q) {
    for (int i = 0; i < q->ncols; i++) {
        if (agg_find(q->cols[i].e)) return true;
    }
    return false;
}

/* What q reads: which of its tables have one row at most, found by the key? */
typedef struct Keyed {
    Fold *f;
    const Select *q;
    size_t scope;
    const Table *t[ITEMS];
    unsigned known;
} Keyed;

static bool keyed_init(Keyed *x, Fold *f, const Select *q, size_t scope) {
    *x = (Keyed){.f = f, .q = q, .scope = scope};
    if (!q->nfrom || q->nfrom > ITEMS) return false;
    for (int k = 0; k < q->nfrom; k++) {
        const FromItem *it = &q->from[k];
        Named n;
        if (it->is_func || it->natural || it->nusing || it->flat || it->part || it->join == JOIN_RIGHT || it->join == JOIN_FULL) return false;
        if (fold_named(f, it, scope, &n)) x->t[k] = n.t;
    }
    return true;
}

/* The item of q whose column e names, or -1. */
static int item_of(const Keyed *x, const Expr *e) {
    int hit = -1;
    for (int k = 0; k < x->q->nfrom; k++) {
        const FromItem *it = &x->q->from[k];
        if (e->table) {
            if (!same(item_called(it), e->table)) continue;
        } else if (x->q->nfrom > 1) {
            ItemCols c;
            bool has = false;
            if (!item_cols(x->f->db, x->f->a, x->q, it, x->scope, &c)) return -1;
            for (int i = 0; i < c.n && !has; i++) has = same(c.names[i], e->name);
            if (!has) continue;
        }
        if (hit >= 0) return -1;
        hit = k;
    }
    return hit;
}

/* e is a constant, or reads what is known already. */
static bool is_known(const Keyed *x, const Expr *e) {
    if (e->kind == EX_LITERAL) return true;
    if (e->kind == EX_UNARY) return is_known(x, e->a);
    const int k = e->kind == EX_COLUMN && !e->star ? item_of(x, e) : -1;
    return k >= 0 && (x->known >> k & 1);
}

/* A term of w that names item k's rowid and what it equals, or NULL. */
static const Expr *key_term(const Keyed *x, const Expr *w, int k) {
    if (!w || w->kind != EX_BINARY) return NULL;
    if (w->op == OP_AND) {
        const Expr *e = key_term(x, w->a, k);
        return e ? e : key_term(x, w->b, k);
    }
    const Table *t = x->t[k];
    for (int side = 0; side < 2 && w->op == OP_EQ && !w->rown; side++) {
        const Expr *c = side ? w->b : w->a, *v = side ? w->a : w->b;
        if (c->kind != EX_COLUMN || c->star) continue;
        const int at = table_find_column(t, c->name);
        if ((at >= 0 ? at == t->ipk : names_rowid(t, c->name)) && item_of(x, c) == k && is_known(x, v)) return w;
    }
    return NULL;
}

/* … for an item of an inner join, in all that every row has to pass. */
static const Expr *key_of(const Keyed *x, int k) {
    if (!x->t[k]) return NULL;
    if (x->q->from[k].join == JOIN_LEFT) return key_term(x, x->q->from[k].on, k);
    const Expr *e = key_term(x, x->q->where, k);
    for (int j = 0; j < x->q->nfrom && !e; j++) {
        if (x->q->from[j].join != JOIN_LEFT) e = key_term(x, x->q->from[j].on, k);
    }
    return e;
}

/* q reads one row of each of its tables at most: WHERE c.id = 7 AND d.id = c.doc. */
static bool one_each(Fold *f, const Select *q, size_t scope) {
    Keyed x;
    if (!keyed_init(&x, f, q, scope)) return false;
    for (bool more = true; more;) {
        more = false;
        for (int k = 0; k < q->nfrom; k++) {
            if ((x.known >> k & 1) || !key_of(&x, k)) continue;
            x.known |= 1u << k;
            more = true;
        }
    }
    return x.known == (1u << q->nfrom) - 1;
}

enum { MANY, ONE_OR_NONE, ONE };

/* How many rows q gives, whatever is stored. */
static int gives(Fold *f, const Select *q, size_t scope, int level) {
    if (q->compound || q->nested || level > DEEP) return MANY;
    if (q->values) return q->nvalues == 1 && !q->limit && !q->offset ? ONE : MANY;
    const Expr *n = q->limit;
    const bool top = n && n->kind == EX_LITERAL && n->lit.type == VT_INT && n->lit.u.i >= 0 && n->lit.u.i <= 1;
    if (!q->ngroup && has_agg(q)) return !n && !q->offset && !q->having ? ONE : ONE_OR_NONE;
    if (!q->nfrom && !q->where && !n && !q->offset) return ONE;
    if (top || (!q->ngroup && !q->nfrom)) return ONE_OR_NONE;
    if (q->ngroup || q->having || q->nctes) return MANY;
    Named in;
    if (q->nfrom == 1 && fold_named(f, &q->from[0], scope, &in) && in.q) {
        const int below = gives(f, in.q, in.scope, level + 1);
        return below == ONE && (q->where || n || q->offset) ? ONE_OR_NONE : below;
    }
    return one_each(f, q, scope) ? ONE_OR_NONE : MANY;
}

/* ---- the names ---- */

static bool visit(void *ud, Expr **at);

static int column_at(const One *o, const char *name) {
    for (int i = 0; i < o->cols.n; i++) {
        if (same(o->cols.names[i], name)) return i;
    }
    return -1;
}

static bool each_window(One *o, WindowSpec *w) {
    for (int i = 0; i < w->npart; i++) {
        if (!visit(o, &w->part[i])) return false;
    }
    for (int i = 0; i < w->norder; i++) {
        if (!visit(o, &w->order[i].e)) return false;
    }
    return (!w->fstart_n || visit(o, &w->fstart_n)) && (!w->fend_n || visit(o, &w->fend_n));
}

static bool each_select(One *o, Select *q);

static bool each_core(One *o, Select *q) {
    const Below *was = o->in, me = {q, was};
    for (int i = 0; i < q->nctes; i++) { /* (they see what is around q) */
        if (!each_select(o, q->ctes[i].sel)) return false;
    }
    for (int k = 0; k < q->nfrom; k++) {
        if (q->from[k].sub && !each_select(o, q->from[k].sub)) return false;
    }
    o->in = &me;
    bool ok = fold_each(q, false, visit, o);
    for (int k = 0; k < q->nfrom && ok; k++) {
        for (int i = 0; i < q->from[k].nargs && ok; i++) ok = visit(o, &q->from[k].args[i]);
    }
    for (int i = 0; i < q->nwin && ok; i++) ok = each_window(o, q->win_specs[i]);
    for (int r = 0; r < q->nvalues && ok; r++) {
        for (int i = 0; i < q->ncols && ok; i++) ok = visit(o, &q->values[r][i]);
    }
    o->in = was;
    return ok;
}

static bool each_select(One *o, Select *q) {
    if (!q->compound) return !q->values && each_core(o, q);
    if (q->nctes) return false;
    for (Select *c = q->compound; c; c = c->next) {
        if (c->values || !each_core(o, c)) return false;
    }
    return (!q->limit || visit(o, &q->limit)) && (!q->offset || visit(o, &q->offset));
}

/* The fts5 table that `it` names, or NULL. */
static const Table *words_of(const One *o, const FromItem *it) {
    Db *db = o->f->db;
    if (it->sub || it->schema || it->flat || it->part) return NULL;
    for (size_t i = 0; i < db->ctes.len && !it->real; i++) {
        if (same(((const Cte *)db->ctes.items[i])->name, it->name)) return NULL;
    }
    const Table *t = catalog_find(&db->catalog, it->name);
    return t && t->fts ? t : NULL;
}

/* Has item `it` of q a column of that name? 1, 0, or -1: not known. */
static int has(const One *o, const Select *q, const FromItem *it, const char *name) {
    const Table *t = words_of(o, it);
    if (t) return table_find_column(t, name) >= 0 || same(name, t->name) || same(name, "rank");
    ItemCols c;
    if (!item_cols(o->f->db, o->f->a, q, it, o->f->db->ctes.len, &c)) return -1;
    for (int i = 0; i < c.n; i++) {
        if (same(c.names[i], name)) return 1;
    }
    return 0;
}

/* Is e, not one of the item's by its qualifier alone, a column of something
 * nearer? 1, 0, or -1: not known. */
static int elsewhere(const One *o, const Expr *e) {
    for (const Below *b = o->in; b; b = b->out) {
        for (int k = 0; k < b->q->nfrom; k++) {
            const FromItem *it = &b->q->from[k];
            if (e->table) {
                if (same(item_called(it), e->table)) return 1;
                continue;
            }
            const int is = has(o, b->q, it, e->name);
            if (is) return is;
        }
    }
    for (int k = 0; k < o->s->nfrom && !e->table; k++) { /* (two of the name: not for here to say) */
        if (k != o->k && has(o, o->s, &o->s->from[k], e->name)) return -1;
    }
    return 0;
}

static Expr *node(Arena *a, ExprKind kind, const Expr *at) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = kind, .off = at->off, .end = at->end, .height = 1};
    return e;
}

/* (SELECT name FROM p), as the column that e was. */
static Expr *value(const One *o, int col, const Expr *e) {
    Arena *a = o->f->a;
    Select *q = arena_alloc(a, sizeof *q);
    *q = (Select){.off = e->off, .ncols = 1, .nfrom = 1, .height = 1, .cols = arena_alloc(a, sizeof *q->cols), .from = arena_alloc(a, sizeof *q->from)};
    Expr *c = node(a, EX_COLUMN, e);
    c->name = o->cols.names[col];
    q->cols[0] = (ResultCol){c, NULL, o->cols.names[col]};
    q->from[0] = (FromItem){.name = o->from, .off = e->off, .join = JOIN_INNER};
    Expr *x = node(a, EX_SUBQUERY, e);
    x->sub = q;
    if (o->coll[col]) {
        Expr *by = node(a, EX_COLLATE, e);
        by->a = x;
        by->coll = o->coll[col];
        x = by;
    }
    x->as_col = true;
    return x;
}

/* … NULL if no row was found, as the column would be: CASE WHEN count(*) > 0 THEN x END. */
static Expr *if_any(Arena *a, Expr *x) {
    Expr *n = node(a, EX_FUNC, x), *none = node(a, EX_LITERAL, x), *more = node(a, EX_BINARY, x), *e = node(a, EX_CASE, x);
    n->name = "count";
    n->star_arg = true;
    none->lit = v_int(0);
    more->op = OP_GT;
    more->a = n;
    more->b = none;
    e->args = arena_alloc(a, sizeof *e->args * 2);
    e->nargs = 2;
    e->args[0] = more;
    e->args[1] = x;
    return e;
}

static bool visit(void *ud, Expr **at) {
    One *o = ud;
    Expr *e = *at;
    if (e->kind == EX_STAR) return o->in == NULL || e->table == NULL || !same(e->table, o->called);
    if (e->kind == EX_COLUMN) {
        const bool named = e->table && same(e->table, o->called);
        const int col = e->table && !named ? -1 : column_at(o, e->name);
        if (col < 0) return !named || elsewhere(o, e) == 1; /* (p.rowid, or an error) */
        const int near = elsewhere(o, e);
        if (near) return near > 0;
        if (e->star || e->json_arg || (o->total && !o->in_where && !o->in_agg && o->in)) return false;
        o->found++;
        if (o->change) *at = value(o, col, e);
        if (o->change && o->total && !o->in_where && !o->in_agg) *at = if_any(o->f->a, *at);
        return true;
    }
    if (e->sub && !each_select(o, e->sub)) return false;
    if (e->win && !each_window(o, e->win)) return false;
    const bool was = o->in_agg;
    if (!o->in && !e->win && aggregate_kind(e) != AGG_NONE) o->in_agg = true;
    const bool ok = fold_below(e, visit, o);
    o->in_agg = was;
    return ok;
}

/* ORDER BY a: a result of that name comes before a column. */
static bool names_result(const Select *s, const Expr *e) {
    if (e->kind == EX_COLLATE) e = e->a;
    for (int i = 0; e->kind == EX_COLUMN && !e->table && i < s->ncols; i++) {
        if (s->cols[i].alias && same(s->cols[i].alias, e->name)) return true;
    }
    return false;
}

/* All expressions of s itself. */
static bool all_names(One *o) {
    Select *s = o->s;
    o->found = 0;
    for (int i = 0; i < s->ncols; i++) {
        ResultCol *rc = &s->cols[i];
        const int col = rc->e->kind == EX_COLUMN ? column_at(o, rc->e->name) : -1;
        if (rc->e->kind != EX_STAR && !visit(o, &rc->e)) return false;
        if (col >= 0 && rc->e->kind != EX_COLUMN) rc->text = o->cols.names[col]; /* (it is called as the column was) */
    }
    for (int i = 0; i < s->ngroup; i++) {
        if (!visit(o, &s->group[i])) return false;
    }
    for (int i = 0; i < s->norder; i++) {
        if (!names_result(s, s->order[i].e) && !visit(o, &s->order[i].e)) return false;
    }
    for (int i = 0; i < s->nwin; i++) {
        if (!each_window(o, s->win_specs[i])) return false;
    }
    if (s->having && !visit(o, &s->having)) return false;
    o->in_where = true;
    bool ok = !s->where || visit(o, &s->where);
    for (int k = 0; k < s->nfrom && ok; k++) {
        ok = !s->from[k].on || visit(o, &s->from[k].on);
        for (int i = 0; i < s->from[k].nargs && ok; i++) ok = visit(o, &s->from[k].args[i]);
    }
    o->in_where = false;
    return ok;
}

/* ---- the query without the item ---- */

static Expr *both(Arena *a, Expr *l, Expr *r) {
    if (!l || !r) return l ? l : r;
    Expr *e = node(a, EX_BINARY, l);
    e->op = OP_AND;
    e->a = l;
    e->b = r;
    e->height = 1 + (l->height > r->height ? l->height : r->height);
    return e;
}

/* The results, with those of the item that a * shows, and what a name of a
 * column alone is called; false: a * whose parts have no name. */
static bool results(const One *o, bool change) {
    Select *s = o->s;
    Arena *a = o->f->a;
    int n = 0;
    ResultCol *to = change ? arena_alloc(a, sizeof *to * (size_t)(s->ncols + (s->nfrom + o->cols.n) * s->ncols + 1)) : NULL;
    for (int i = 0; i < s->ncols; i++) {
        const ResultCol rc = s->cols[i];
        if (rc.e->kind != EX_STAR || (rc.e->table && !same(rc.e->table, o->called))) {
            if (change) to[n++] = rc;
            continue;
        }
        for (int k = 0; k < s->nfrom; k++) {
            if (k == o->k) {
                for (int c = 0; c < o->cols.n; c++) {
                    if (change) to[n++] = (ResultCol){value(o, c, rc.e), o->cols.names[c], o->cols.names[c]};
                }
                continue;
            }
            if (rc.e->table) continue;
            const char *name = item_called(&s->from[k]);
            if (!*name && s->nfrom > 2) return false;
            if (!change) continue;
            Expr *all = node(a, EX_STAR, rc.e);
            all->table = s->nfrom > 2 ? name : NULL;
            to[n++] = (ResultCol){all, NULL, rc.text};
        }
    }
    if (change) s->cols = to, s->ncols = n;
    return true;
}

/* Constants among GROUP BY and ORDER BY sort nothing. */
static bool is_value(const Expr *e) {
    if (e->kind == EX_COLLATE) e = e->a;
    return e->kind == EX_SUBQUERY && e->as_col;
}

static void drop_values(Select *s, const One *o) {
    int n = 0;
    for (int i = 0; i < s->ngroup; i++) {
        if (!is_value(s->group[i]) || (!n && i == s->ngroup - 1)) s->group[n++] = s->group[i];
    }
    s->ngroup = n;
    n = 0;
    for (int i = 0; i < s->norder; i++) {
        if (!is_value(s->order[i].e)) s->order[n++] = s->order[i];
    }
    s->norder = n;
    (void)o;
}

/* EXISTS (SELECT 1 FROM p) */
static Expr *there_is(const One *o, const FromItem *it) {
    Arena *a = o->f->a;
    const Expr at = {.off = it->off, .end = it->off};
    Expr *x = node(a, EX_EXISTS, &at), *one = node(a, EX_LITERAL, &at);
    one->lit = v_int(1);
    x->sub = arena_alloc(a, sizeof *x->sub);
    *x->sub = (Select){.off = it->off, .ncols = 1, .nfrom = 1, .height = 1, .cols = arena_alloc(a, sizeof *x->sub->cols), .from = arena_alloc(a, sizeof *x->sub->from)};
    x->sub->cols[0] = (ResultCol){one, NULL, "1"};
    x->sub->from[0] = (FromItem){.name = o->from, .off = it->off, .join = JOIN_INNER};
    return x;
}

static bool take_out(One *o) {
    Select *s = o->s;
    const FromItem *it = &s->from[o->k];
    Db *db = o->f->db;
    Arena *a = o->f->a;
    Cte *c = NULL;
    for (size_t i = it->sub || it->schema || it->real ? 0 : db->ctes.len; i-- > 0 && !c;) {
        if (same(((Cte *)db->ctes.items[i])->name, it->name)) c = db->ctes.items[i];
    }
    if (c) {
        o->from = c->name;
    } else { /* (it becomes the last WITH table of s) */
        Named n;
        if (!fold_named(o->f, it, db->ctes.len, &n) || db->ctes.len < (size_t)s->nctes) return false;
        const size_t base = db->ctes.len - (size_t)s->nctes;
        for (int i = 0; i < s->nctes; i++) {
            if (db->ctes.items[base + (size_t)i] != &s->ctes[i]) return false;
        }
        Cte *all = arena_alloc(a, sizeof *all * (size_t)(s->nctes + 1));
        for (int i = 0; i < s->nctes; i++) {
            all[i] = s->ctes[i];
            db->ctes.items[base + (size_t)i] = &all[i];
        }
        c = &all[s->nctes];
        Select *q = it->sub;
        if (!q) { /* a view */
            q = arena_alloc(a, sizeof *q);
            Expr *star = arena_alloc(a, sizeof *star);
            *star = (Expr){.kind = EX_STAR, .off = it->off, .end = it->off, .height = 1};
            *q = (Select){.off = it->off, .ncols = 1, .nfrom = 1, .height = 1, .cols = arena_alloc(a, sizeof *q->cols), .from = arena_alloc(a, sizeof *q->from)};
            q->cols[0] = (ResultCol){star, NULL, "*"};
            q->from[0] = *it;
            q->from[0].on = NULL;
            q->from[0].join = JOIN_INNER;
            q->from[0].comma = false;
        }
        char name[32];
        snprintf(name, sizeof name, "(row %u)", it->off);
        char *kept = arena_alloc(a, strlen(name) + 1);
        memcpy(kept, name, strlen(name) + 1);
        *c = (Cte){.name = kept, .sel = q, .cols = it->names ? it->names->cols : NULL, .ncols = it->names ? it->names->ncols : 0, .outer = o->f->outer, .scope = db->ctes.len};
        vec_push(&db->ctes, c);
        s->ctes = all;
        s->nctes++;
        o->from = kept;
    }
    o->change = true;
    if (!all_names(o) || !results(o, true)) return false;
    c->reads += 2 + o->found; /* (whatever each place wants, it is stored for all) */
    drop_values(s, o);
    s->where = both(a, s->where, it->on);
    if (!o->sure && !o->keyed) s->where = both(a, there_is(o, it), s->where);
    FromItem *from = arena_alloc(a, sizeof *from * (size_t)s->nfrom);
    int n = 0;
    for (int k = 0; k < s->nfrom; k++) {
        if (k == o->k) continue;
        from[n] = s->from[k];
        if (!n && k) { /* (the first one now) */
            s->where = both(a, s->where, from[n].on);
            from[n].on = NULL;
            from[n].join = s->from[0].join;
            from[n].comma = false;
        }
        n++;
    }
    s->from = from;
    s->nfrom = n;
    return true;
}

static bool large(const One *o, int k) {
    const Table *t = words_of(o, &o->s->from[k]);
    if (t) return (table_cold(t) ? t->root_rows : t->rows.len) > LARGE_TABLE_ROWS;
    const Select one = {.nfrom = 1, .from = &o->s->from[k]};
    return query_reads_large(o->f->db, o->f->a, &one, o->f->db->ctes.len);
}

/* Item k may go. */
static bool goes(Fold *f, Select *s, int k, One *o) {
    const FromItem *it = &s->from[k];
    Named n;
    *o = (One){.f = f, .s = s, .k = k, .called = item_called(it)};
    if (it->is_func || (it->join != JOIN_INNER && it->join != JOIN_CROSS) || it->indexed_by || !*o->called) return false;
    if (!k && s->from[1].join != JOIN_INNER && s->from[1].join != JOIN_CROSS) return false; /* (its row is there without another's) */
    const int rows = fold_named(f, it, f->db->ctes.len, &n) && n.q ? gives(f, n.q, n.scope, 0) : MANY;
    if (rows == MANY) return false;
    o->sure = rows == ONE;
    bool any = false;
    for (int j = 0; j < s->nfrom; j++) {
        if (j != k && same(item_called(&s->from[j]), o->called)) return false;
        any = any || (j != k && large(o, j));
    }
    if (!any || !item_cols(f->db, f->a, s, it, f->db->ctes.len, &o->cols) || !o->cols.n || o->cols.n > COLS) return false;
    const Select look = {.nfrom = 1, .from = (FromItem *)it, .off = it->off};
    for (int c = 0; c < o->cols.n; c++) {
        const Expr e = {.kind = EX_COLUMN, .name = o->cols.names[c], .table = o->called};
        const int by = item_collation(f->db, f->a, &look, f->db->ctes.len, 0, &e, f->outer);
        if (by < 0) return false;
        o->coll[c] = by;
    }
    o->total = !s->ngroup && (has_agg(s) || (s->having != NULL));
    if (o->total && s->having) return false;
    return all_names(o) && results(o, false);
}

/* Table k of s, whose row s asks for by the key (FROM chunks a, chunks b WHERE
 * a.id = 7 AND …), as the query for that row; false: it is none, or every
 * table has one row. */
static bool by_key(Fold *f, const Select *s, int k, FromItem *to) {
    Keyed x;
    if (!keyed_init(&x, f, s, f->db->ctes.len) || s->from[k].join == JOIN_LEFT) return false;
    const Expr *w = key_of(&x, k);
    if (!w || one_each(f, s, f->db->ctes.len)) return false;
    Arena *a = f->a;
    const FromItem *it = &s->from[k];
    Select *q = arena_alloc(a, sizeof *q);
    Expr *star = arena_alloc(a, sizeof *star);
    *star = (Expr){.kind = EX_STAR, .off = it->off, .end = it->off, .height = 1};
    *q = (Select){.off = it->off, .ncols = 1, .nfrom = 1, .height = 1, .cols = arena_alloc(a, sizeof *q->cols), .from = arena_alloc(a, sizeof *q->from)};
    q->cols[0] = (ResultCol){star, NULL, "*"};
    q->from[0] = *it;
    q->from[0].on = NULL;
    q->from[0].join = JOIN_INNER;
    q->from[0].comma = false;
    q->where = ast_copy_expr(a, w, NULL, NULL);
    *to = *it;
    to->sub = q;
    to->alias = item_called(it);
    to->name = NULL;
    return true;
}

bool fold_one_rows(Fold *f, Select *s) {
    bool any = false;
    if (s->nested) return false;
    for (int k = 0; k < s->nfrom && s->nfrom > 1; k++) {
        One o;
        const FromItem was = s->from[k];
        bool go = goes(f, s, k, &o);
        if (!go && !was.sub && by_key(f, s, k, &s->from[k])) {
            go = goes(f, s, k, &o);
            o.keyed = true;
            if (!go) s->from[k] = was;
        }
        if (!go) continue;
        if (!take_out(&o)) return any;
        any = true;
        k--;
    }
    return any;
}
