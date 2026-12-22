/* Scans that read only an index's columns, in SQLite's order: see scan_covering in exec_int.h. */
#include "select_int.h"
#include "colindex.h"

#include <string.h>

/* Marks in used the columns of the one table that e reads; false if e
 * reads something an index cannot give (*, subqueries, MATCH). */
static bool cols_used(const Expr *e, bool *used, int ncols) {
    if (!e) return true;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->kind == EX_STAR || e->kind == EX_MATCH ||
        e->kind == EX_FTS_AUX) {
        return false;
    }
    if (e->kind == EX_COLUMN) {
        if (e->depth == 0 && e->col >= 0 && e->col < ncols) used[e->col] = true;
        return true;
    }
    if (!cols_used(e->a, used, ncols) || !cols_used(e->b, used, ncols) || !cols_used(e->c, used, ncols)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!cols_used(e->args[i], used, ncols)) return false;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (!cols_used(e->agg_order[i].e, used, ncols)) return false;
    }
    if (e->win) {
        for (int i = 0; i < e->win->npart; i++) {
            if (!cols_used(e->win->part[i], used, ncols)) return false;
        }
        for (int i = 0; i < e->win->norder; i++) {
            if (!cols_used(e->win->order[i].e, used, ncols)) return false;
        }
    }
    return true;
}

static bool key_covers(const TableKey *k, const bool *used, int ncols, int ipk) {
    for (int c = 0; c < ncols; c++) {
        if (!used[c] || c == ipk) continue;
        bool in = false;
        for (int j = 0; j < k->n && !in; j++) in = k->cols[j] == c;
        if (!in) return false;
    }
    return true;
}

/* A one-table scan that nothing narrowed, reading only columns that one
 * index holds (with the rowid): SQLite scans that index instead of the
 * table ("USING COVERING INDEX"), so rows come in its order; so do we.
 * Only when exactly one index covers them (SQLite's choice among several
 * depends on its size estimates). */
/* For collated_walk's qsort (one statement at a time). */
static _Thread_local const Table *cw_table;
static _Thread_local const TableKey *cw_key;

static int cw_cmp(const void *a, const void *b) {
    const Row *x = cw_table->rows.items[*(const uint32_t *)a], *y = cw_table->rows.items[*(const uint32_t *)b];
    for (int j = 0; j < cw_key->n; j++) {
        int col = cw_key->cols[j];
        Value u = col == cw_table->ipk ? v_int(x->rowid) : x->vals[col];
        Value v = col == cw_table->ipk ? v_int(y->rowid) : y->vals[col];
        int c = value_compare_coll(u, v, key_coll(cw_table, cw_key, j));
        if (c) return c;
    }
    return (x->rowid > y->rowid) - (x->rowid < y->rowid);
}

void scan_by_key(Scan *sc, const TableKey *k) {
    const Table *t = sc->sl->src[0].t;
    const size_t n = sc->ix ? sc->ix_n : sc->end - sc->next;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof *pos * (n + 1));
    for (size_t i = 0; i < n; i++) pos[i] = sc->ix ? sc->ix[i] : (uint32_t)(sc->next + i);
    cw_table = t;
    cw_key = k;
    qsort(pos, n, sizeof *pos, cw_cmp);
    sc->ix = pos;
    sc->ix_n = n;
    sc->ix_key = NULL;
    sc->next = 0;
}

/* The rows in the order of SQLite's index under its collation (equal
 * keys by rowid), for a covering walk of one table: the first row of a
 * DISTINCT or GROUP BY group then is SQLite's. */
static void collated_walk(Scan *sc, const Table *t, const TableKey *k) {
    size_t n = t->rows.len;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof *pos * (n + 1));
    for (size_t i = 0; i < n; i++) pos[i] = (uint32_t)i;
    cw_table = t;
    cw_key = k;
    qsort(pos, n, sizeof *pos, cw_cmp);
    sc->ix = pos;
    sc->ix_n = n;
    sc->ix_key = NULL; /* (not in BINARY order: no ORDER BY from it) */
    sc->next = 0;
    sc->narrowed = true;
    sc->covering = true;
    sc->order_col = k->cols[0];
}

void scan_covering(Scan *sc, const Select *s) {
    const SourceList *sl = sc->sl;
    if (sc->done || sl->n == 0 || sl->n > 4) return;
    int src = sl->n == 1 ? 0 : sc->ord ? sc->ord[0] : 0; /* the outermost table */
    if (sl->n == 1 ? sc->narrowed : (!access_level_scans(sc, src) || sc->items[0].sub)) return;
    Table *t = sl->src[src].t;
    if (t->fts || t->auto_index || t->origin || t->rows.len < 2 || t->rows.len > 4096) return;
    /* columns of the outermost table the query reads (wide-row offsets in joins) */
    int width = sl->n == 1 ? t->ncols : sl->width;
    bool *used = arena_alloc(sc->ctx->arena, (size_t)width + 1);
    for (int i = 0; i < s->ncols; i++) {
        if (!cols_used(s->cols[i].e, used, width)) return;
    }
    if (!cols_used(s->where, used, width) || !cols_used(s->having, used, width)) return;
    for (int i = 0; i < s->ngroup; i++) {
        if (!cols_used(s->group[i], used, width)) return;
    }
    for (int i = 0; i < s->norder; i++) {
        if (!cols_used(s->order[i].e, used, width)) return;
    }
    for (int j = 1; j < sl->n; j++) {
        if (!cols_used(sc->items[j].on, used, width)) return;
    }
    if (sl->n > 1) { /* the outermost table's columns only */
        bool *own = arena_alloc(sc->ctx->arena, (size_t)t->ncols + 1);
        for (int c = 0; c < t->ncols; c++) own[c] = used[sl->src[src].base + c];
        used = own;
    }
    bool any = false;
    for (int c = 0; c < t->ncols; c++) any = any || (used[c] && c != t->ipk);
    const TableKey *hit = NULL;
    int n = 0;
    for (size_t i = 0; i < t->keys.len; i++) {
        if (key_covers(&t->keys.items[i], used, t->ncols, t->ipk)) hit = &t->keys.items[i], n++;
    }
    for (size_t i = 0; i < t->indexes.len; i++) {
        if (key_covers(&t->indexes.items[i], used, t->ncols, t->ipk)) hit = &t->indexes.items[i], n++;
    }
    /* only the rowid read: SQLite walks an index only when it is the one */
    if (n != 1 || hit->cols[0] == t->ipk) return;
    if (!any && (t->keys.len + t->indexes.len != 1 || t->ncols <= hit->n + (t->ipk >= 0))) return; /* not narrower */
    for (int i = 0; i < hit->n; i++) { /* our column indexes are in BINARY order, SQLite's in the key's collation */
        if (key_coll(t, hit, i)) {
            if (sl->n == 1) collated_walk(sc, t, hit);
            return;
        }
    }
    int col = hit->cols[0];
    int nkey;
    colidx_build_now(t, col);
    const int *key = colidx_key(t, col, &nkey);
    if (!key || nkey != hit->n || memcmp(key, hit->cols, sizeof(int) * (size_t)nkey) != 0) return; /* another index leads with col */
    if (sl->n == 1) {
        if (scan_index_order(sc, col)) sc->covering = true;
        return;
    }
    const uint32_t *pos;
    size_t np;
    if (!colidx_range(t, col, NULL, false, NULL, false, &pos, &np) || np != t->rows.len) return;
    sc->cover_ix = pos;
    sc->cover_n = np;
    sc->cover_src = src;
    sc->outer = NULL; /* (it only had terms on column copies) */
    sc->order_col = col; /* (for EXPLAIN) */
    sc->covering = true;
}
