#include "itemcols.h"
#include "catalog.h"
#include "cold.h"
#include "fold_int.h"

#include <string.h>

enum { DEEP = 8, SHOWN = 2000 };

typedef struct Look {
    Db *db;
    Arena *a;
    int level;
    const EvalCtx *out; /* the query around the one that reads all this, for collations (NULL: none) */
} Look;

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

const char *item_called(const FromItem *it) { return it->flat ? it->flat->name : it->alias ? it->alias : it->sub ? "" : it->name; }

/* What `it`, in q, names; false: not known. */
static bool named(const Look *l, const Select *q, const FromItem *it, size_t sees, Named *n) {
    Fold f = {.db = l->db, .a = l->a};
    if (it->flat || it->part || it->is_func || l->level > DEEP) return false;
    for (int i = 0; i < q->nctes && !it->sub && !it->real; i++) { /* (its own WITH tables, unless it runs already) */
        bool there = false;
        for (size_t j = 0; j < sees && !there; j++) there = l->db->ctes.items[j] == &q->ctes[i];
        if (!there && same(q->ctes[i].name, it->name)) return false;
    }
    return fold_named(&f, it, sees, n);
}

static bool show(const Look *l, ItemCols *out, const char *name) {
    if (!name || out->n == SHOWN) return false;
    if (out->n % 32 == 0) {
        const char **more = arena_alloc_raw(l->a, sizeof *more * (size_t)(out->n + 32));
        if (out->n) memcpy(more, out->names, sizeof *more * (size_t)out->n);
        out->names = more;
    }
    out->names[out->n++] = name;
    return true;
}

/* Does a * of q show columns that are of two tables (b FULL JOIN a USING (id))? */
static bool merged(const Select *q) {
    for (int k = 0; k < q->nfrom; k++) {
        if ((q->from[k].join == JOIN_RIGHT || q->from[k].join == JOIN_FULL) && (q->from[k].natural || q->from[k].nusing)) return true;
    }
    return false;
}

static void results(const Look *l, const Select *q, size_t sees, ItemCols *out);

static bool columns(const Look *l, const Select *q, const FromItem *it, size_t sees, ItemCols *out) {
    Named n;
    *out = (ItemCols){0};
    if (it->natural || it->nusing || !named(l, q, it, sees, &n)) return false;
    if (n.t) {
        out->names = arena_alloc_raw(l->a, sizeof *out->names * (size_t)(n.t->ncols + 1));
        for (int i = 0; i < n.t->ncols; i++) out->names[out->n++] = n.t->cols[i].name;
        return true;
    }
    if (n.ncols) {
        out->names = n.cols;
        out->n = n.ncols;
        return true;
    }
    results(&(Look){l->db, l->a, l->level + 1, l->out}, n.q, n.scope, out);
    for (int i = 0; i < out->n && !out->more; i++) { /* (a second one of a name gets another when it is stored) */
        for (int j = 0; j < i && !out->more; j++) out->more = same(out->names[i], out->names[j]);
    }
    return !out->more;
}

static void results(const Look *l, const Select *q, size_t sees, ItemCols *out) {
    out->more = q->compound && q->nctes; /* (what its cores name may be one of them) */
    if (q->compound) q = q->compound;
    out->more = out->more || q->values;
    for (int i = 0; i < q->ncols && !out->more; i++) {
        const ResultCol *rc = &q->cols[i];
        if (rc->e->kind != EX_STAR) {
            out->more = !show(l, out, rc->alias ? rc->alias : rc->e->kind == EX_COLUMN ? rc->e->name : rc->text);
            continue;
        }
        out->more = merged(q);
        for (int k = 0; k < q->nfrom && !out->more; k++) {
            ItemCols own;
            if (rc->e->table && !same(item_called(&q->from[k]), rc->e->table)) continue;
            out->more = !columns(l, q, &q->from[k], sees, &own);
            for (int c = 0; c < own.n && !out->more; c++) out->more = !show(l, out, own.names[c]);
        }
    }
}

bool item_cols(Db *db, Arena *a, const Select *q, const FromItem *it, size_t sees, ItemCols *out) {
    return columns(&(Look){db, a, 0, NULL}, q, it, sees, out);
}

void query_cols(Db *db, Arena *a, const Select *q, size_t sees, ItemCols *out) {
    *out = (ItemCols){0};
    results(&(Look){db, a, 0, NULL}, q, sees, out);
}

static const Expr *result(const Look *l, const Select *q, size_t sees, int pos) {
    if (q->values) return NULL;
    for (int i = 0; i < q->ncols; i++) {
        const ResultCol *rc = &q->cols[i];
        if (rc->e->kind != EX_STAR) {
            if (pos-- == 0) return rc->e;
            continue;
        }
        if (merged(q)) return NULL;
        for (int k = 0; k < q->nfrom; k++) {
            const FromItem *it = &q->from[k];
            ItemCols own;
            if (rc->e->table && !same(item_called(it), rc->e->table)) continue;
            if (!columns(l, q, it, sees, &own)) return NULL;
            if (pos >= own.n) {
                pos -= own.n;
                continue;
            }
            const char *table = item_called(it);
            if (!*table && q->nfrom > 1) return NULL; /* (no name reaches it) */
            Expr *e = arena_alloc(l->a, sizeof *e);
            *e = (Expr){.kind = EX_COLUMN, .off = rc->e->off, .end = rc->e->end, .name = own.names[pos], .table = *table ? table : NULL};
            return e;
        }
    }
    return NULL;
}

const Expr *query_col(Db *db, Arena *a, const Select *q, size_t sees, int pos) { return result(&(Look){db, a, 0, NULL}, q, sees, pos); }

static const Column *stored(const Look *l, const Select *q, size_t sees, const Expr *e, const Table **t);

/* … the one of item `it` called so. *has: there is one. */
static const Column *stored_in(const Look *l, const Select *q, const FromItem *it, size_t sees, const char *name, const Table **t, bool *has) {
    *has = true;
    if (it->flat) {
        for (int i = 0; i < it->flat->ncols; i++) {
            const Expr *e = it->flat->cols[i];
            if (!same(it->flat->names[i], name)) continue;
            if (e->kind != EX_COLUMN || e->star < 1 || e->star_depth || e->star_src >= q->nfrom) return NULL;
            const FromItem *own = &q->from[e->star_src];
            *t = own->real ? catalog_find(&l->db->catalog, own->name) : NULL;
            return *t && e->star <= (*t)->ncols ? &(*t)->cols[e->star - 1] : NULL;
        }
        *has = false;
        return NULL;
    }
    Named n;
    if (!named(l, q, it, sees, &n)) return NULL;
    if (n.t) {
        static char text[] = "rowid";
        static const Column rowid = {.name = text, .aff = AFF_INTEGER, .not_null = true};
        int c = table_find_column(n.t, name);
        const bool is_rowid = c < 0 && names_rowid(n.t, name);
        if (is_rowid) c = n.t->ipk;
        *has = c >= 0 || is_rowid;
        *t = n.t;
        return c >= 0 ? &n.t->cols[c] : is_rowid ? &rowid : NULL;
    }
    ItemCols own;
    if (!columns(l, q, it, sees, &own)) return NULL;
    int at = 0;
    while (at < own.n && !same(own.names[at], name)) at++;
    *has = at < own.n;
    const Look in = {l->db, l->a, l->level + 1, l->out};
    const Expr *e = *has && !n.q->compound ? result(&in, n.q, n.scope, at) : NULL;
    return e && e->kind == EX_COLUMN ? stored(&in, n.q, n.scope, e, t) : NULL;
}

static const Column *stored(const Look *l, const Select *q, size_t sees, const Expr *e, const Table **t) {
    const Column *hit = NULL;
    if (e->star) return NULL;
    for (int k = 0; k < q->nfrom; k++) {
        const FromItem *it = &q->from[k];
        const Table *own = NULL;
        bool has;
        if (it->part || (e->table && !same(item_called(it), e->table))) continue;
        const Column *c = stored_in(l, q, it, sees, e->name, &own, &has);
        if (!has) continue;
        if (!c || hit) return NULL;
        hit = c;
        *t = own;
    }
    return hit;
}

const Column *item_stored(Db *db, Arena *a, const Select *q, size_t sees, const Expr *e, const Table **t) {
    return e && e->kind == EX_COLUMN ? stored(&(Look){db, a, 0, NULL}, q, sees, e, t) : NULL;
}

enum { COLL_NONE = -1, COLL_UNSURE = -2 };

static int collation(const Look *l, const Select *q, size_t sees, const Expr *e);

/* … of result number at of q, which is no compound or one core of it. */
static int result_collation(const Look *l, const Select *q, size_t sees, int at) {
    if (!q->values) {
        const Expr *e = result(l, q, sees, at);
        return e ? collation(l, q, sees, e) : COLL_UNSURE;
    }
    for (int r = 0; r < q->nvalues; r++) {
        if (fold_collate(q->values[r][at])) return COLL_UNSURE;
    }
    return COLL_NONE;
}

/* … of the column of item `it` called so; COLL_NONE: it has no such one. */
static int collation_in(const Look *l, const Select *q, const FromItem *it, size_t sees, const char *name) {
    const Table *t = NULL;
    bool has;
    const Column *c = stored_in(l, q, it, sees, name, &t, &has);
    if (!has || c) return has ? c->coll : COLL_NONE;
    Named n;
    ItemCols own;
    if (it->flat || !named(l, q, it, sees, &n) || n.t || !columns(l, q, it, sees, &own)) return COLL_UNSURE;
    int at = 0;
    while (at < own.n && !same(own.names[at], name)) at++;
    const Look in = {l->db, l->a, l->level + 1, l->out};
    for (const Select *s = n.q->compound ? n.q->compound : n.q; s; s = n.q->compound ? s->next : NULL) {
        const int by = result_collation(&in, s, n.scope, at);
        if (by != COLL_NONE) return by;
    }
    return COLL_BINARY; /* (a column has one, whatever it is made of) */
}

/* e is a column of a query outside. */
static int outer_collation(const Look *l, const Expr *e) {
    for (const EvalCtx *c = l->out; c; c = c->parent) {
        const SourceList *sl = c->scope;
        int hit = COLL_NONE;
        for (int k = 0; sl && k < sl->n; k++) {
            const int at = source_column(&sl->src[k], e->table, e->name, 0);
            if (at >= 0) hit = hit == COLL_NONE ? sl->src[k].t->cols[at].coll : COLL_UNSURE;
        }
        if (hit != COLL_NONE) return hit;
    }
    return COLL_UNSURE;
}

/* The collation of e, a result of q: a column's own, that of a COLLATE. */
static int collation(const Look *l, const Select *q, size_t sees, const Expr *e) {
    e = bare_column(e);
    if (e->kind == EX_COLLATE) return e->coll;
    if (e->kind != EX_COLUMN) {
        const Expr *by = fold_collate(e);
        return by ? by->coll : COLL_NONE;
    }
    if (e->star) return COLL_UNSURE;
    int hit = COLL_NONE;
    for (int k = 0; k < q->nfrom; k++) {
        const FromItem *it = &q->from[k];
        if (it->part || (e->table && !same(item_called(it), e->table))) continue;
        const int own = collation_in(l, q, it, sees, e->name);
        if (own == COLL_NONE) continue;
        if (hit != COLL_NONE || own == COLL_UNSURE) return COLL_UNSURE;
        hit = own;
    }
    return hit == COLL_NONE ? outer_collation(l, e) : hit;
}

int item_collation(Db *db, Arena *a, const Select *q, size_t sees, int pos, const Expr *e, const EvalCtx *out) {
    const Look l = {db, a, 0, out};
    const int by = e ? collation(&l, q, sees, e) : result_collation(&l, q, sees, pos);
    return by == COLL_UNSURE ? -1 : by == COLL_NONE ? COLL_BINARY : by;
}

static bool distance(const Look *l, const Select *q, size_t sees, const Expr *e);

/* … behind the column of item `it` called so. */
static bool distance_in(const Look *l, const Select *q, const FromItem *it, size_t sees, const char *name) {
    for (int i = 0; it->flat && i < it->flat->ncols; i++) {
        if (same(it->flat->names[i], name)) return expr_names_distance(it->flat->cols[i]);
    }
    Named n;
    ItemCols own;
    if (it->flat || !named(l, q, it, sees, &n) || n.t || n.q->compound || !columns(l, q, it, sees, &own)) return false;
    const Look in = {l->db, l->a, l->level + 1, l->out};
    for (int i = 0; i < own.n; i++) {
        if (same(own.names[i], name)) return distance(&in, n.q, n.scope, result(&in, n.q, n.scope, i));
    }
    return false;
}

static bool distance(const Look *l, const Select *q, size_t sees, const Expr *e) {
    if (!e || expr_names_distance(e)) return e != NULL;
    if (e->kind == EX_COLUMN) {
        for (int k = 0; k < q->nfrom && !e->star; k++) {
            const FromItem *it = &q->from[k];
            if (!it->part && (!e->table || same(item_called(it), e->table)) && distance_in(l, q, it, sees, e->name)) return true;
        }
        return false;
    }
    if (distance(l, q, sees, e->a) || distance(l, q, sees, e->b)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (distance(l, q, sees, e->args[i])) return true;
    }
    return false;
}

bool item_names_distance(Db *db, Arena *a, const Select *q, size_t sees, const Expr *e) { return distance(&(Look){db, a, 0, NULL}, q, sees, e); }

static bool large(const Look *l, const Select *q, size_t sees) {
    if (q->compound && q->nctes) return false;
    for (const Select *c = q->compound ? q->compound : q; c; c = q->compound ? c->next : NULL) {
        for (int k = 0; k < c->nfrom; k++) {
            Named n;
            if (!named(l, c, &c->from[k], sees, &n)) continue;
            if (n.t ? (table_cold(n.t) ? n.t->root_rows : n.t->rows.len) > LARGE_TABLE_ROWS : large(&(Look){l->db, l->a, l->level + 1, l->out}, n.q, n.scope)) return true;
        }
    }
    return false;
}

bool query_reads_large(Db *db, Arena *a, const Select *q, size_t sees) { return large(&(Look){db, a, 0, NULL}, q, sees); }

/* ---- of stored tables alone ---- */

const Table *item_table(Db *db, const FromItem *it, size_t sees) {
    if (it->is_func || it->sub || it->flat || it->part) return NULL;
    for (size_t i = 0; i < sees && i < db->ctes.len && !it->real; i++) {
        if (same(((const Cte *)db->ctes.items[i])->name, it->name)) return NULL;
    }
    const Table *t = catalog_find(&db->catalog, it->name);
    return t && !t->view_sql && !t->fts && !(it->stored && t->temp) ? t : NULL;
}

const Expr *bare_column(const Expr *x) {
    while (x && (x->kind == EX_CAST || (x->kind == EX_UNARY && x->op == OP_POS))) x = x->a;
    return x;
}
