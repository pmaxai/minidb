/* Scans that read only an index's columns, in SQLite's order: see scan_covering in exec_int.h. */
#include "select_int.h"
#include "colindex.h"

#include <string.h>

/* A scan that nothing narrowed, reading only columns that one index holds
 * (with the rowid): SQLite scans that index instead of the table ("USING
 * COVERING INDEX"), so rows come in its order; so do we. Joins: also an
 * index walked for the order it gives. Which one: joincost.c. */
/* For the qsort below (one statement at a time). */
static _Thread_local const Table *cw_table;
static _Thread_local const TableKey *cw_key;

static int cw_cmp(const void *a, const void *b) {
    const Row *x = cw_table->rows.items[*(const uint32_t *)a], *y = cw_table->rows.items[*(const uint32_t *)b];
    for (int j = 0; j < cw_key->n; j++) {
        int col = cw_key->cols[j];
        Value u = col == cw_table->ipk ? v_int(x->rowid) : x->vals[col];
        Value v = col == cw_table->ipk ? v_int(y->rowid) : y->vals[col];
        int c = value_compare_coll(u, v, key_coll(cw_table, cw_key, j));
        if (c) return cw_key->desc && cw_key->desc[j] ? -c : c;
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

/* Is walking k the same as walking our index on its first column? Those
 * are ascending in BINARY order. */
static bool plain_walk(Table *t, const TableKey *k) {
    for (int i = 0; i < k->n; i++) {
        if (key_coll(t, k, i) || (k->desc && k->desc[i])) return false;
    }
    int nkey;
    colidx_build_now(t, k->cols[0]);
    const int *key = colidx_key(t, k->cols[0], &nkey);
    return key && nkey == k->n && memcmp(key, k->cols, sizeof(int) * (size_t)nkey) == 0;
}

/* Every row's position in the order of index k (equal keys by rowid). */
static const uint32_t *key_order(Scan *sc, const Table *t, const TableKey *k) {
    const size_t n = t->rows.len;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof *pos * (n + 1));
    for (size_t i = 0; i < n; i++) pos[i] = (uint32_t)i;
    cw_table = t;
    cw_key = k;
    qsort(pos, n, sizeof *pos, cw_cmp);
    return pos;
}

void scan_covering(Scan *sc, const Select *s) {
    const SourceList *sl = sc->sl;
    if (sc->done || sc->failed || !sl->n || s->from != sc->items) return;
    const int src = sc->ord ? sc->ord[0] : 0; /* the outermost table */
    if (sl->n == 1 ? sc->narrowed : (!sc->walk || !access_level_scans(sc, src))) return;
    Table *t = sl->src[src].t;
    if (t->fts || t->auto_index || t->origin || t->rows.len < 2 || t->rows.len > 4096) return;
    const TableKey *k = sl->n == 1 ? access_walk(sc, s->where) : sc->walk;
    if (!k || k->cols[0] == t->ipk) return;
    const bool plain = plain_walk(t, k);
    if (sl->n == 1) {
        if (plain) {
            if (!scan_index_order(sc, k->cols[0])) return;
        } else {
            sc->ix = key_order(sc, t, k);
            sc->ix_n = t->rows.len;
            sc->ix_key = NULL; /* (not in BINARY order: no ORDER BY from it) */
            sc->next = 0;
            sc->narrowed = true;
        }
    } else {
        if (!plain) sc->cover_ix = key_order(sc, t, k);
        else if (!colidx_range(t, k->cols[0], NULL, false, NULL, false, &sc->cover_ix, &sc->cover_n) || sc->cover_n != t->rows.len) return;
        sc->cover_n = t->rows.len;
        sc->cover_src = src;
        sc->rev0 = sc->walk_back;
        sc->outer = NULL; /* (it only had terms on column copies) */
    }
    sc->order_col = k->cols[0]; /* (for EXPLAIN) */
    sc->covering = true;
}

/* Of the first sixteenth of the walk, how many rows pass the conditions on
 * the table alone (some of them asked): enough to find keep rows there? */
static bool found_soon(Scan *sc, const Table *t, bool back, int64_t keep) {
    enum { SAMPLE = 256 };
    if (!sc->own) return true;
    EvalCtx *ctx = sc->outer ? sc->outer->ctx : NULL;
    if (!ctx) return true; /* (they are tested on every row either way) */
    const EvalCtx was = *ctx;
    size_t passed = 0;
    const size_t part = sc->cover_n / 16, step = part / SAMPLE ? part / SAMPLE : 1;
    for (size_t x = 0; x < SAMPLE; x++) {
        const size_t i = x * step < part ? x * step : part - 1;
        const Row *r = t->rows.items[sc->cover_ix[back ? sc->cover_n - 1 - i : i]];
        Value v;
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        if (!eval_expr(ctx, sc->own, &v)) break; /* (the join's own test reports it) */
        passed += value_truth(v) == 1;
    }
    *ctx = was;
    return passed && (uint64_t)keep * step * SAMPLE / passed < part;
}

/* ORDER BY an indexed column of the outermost table with a LIMIT: rows are
 * read in the index's order, all over memory, which pays for a small part. */
bool scan_walk_for(Scan *sc, int k, int col, bool desc, int64_t keep) {
    Table *t = sc->sl->src[k].t;
    if (sc->outer && sc->outer->ix) { /* a range of that index */
        if (!scan_sorted_by(sc->outer, &col, 1)) return false;
        if (desc) scan_reverse(sc->outer);
        return true;
    }
    const size_t n = t->rows.len;
    if (!sc->walk || sc->walk->cols[0] != col || !colidx_of(t, col) || (uint64_t)keep > n / 16 || n < 1024) return false;
    const uint32_t *run;
    size_t nrun = 0;
    if (!colidx_range(t, col, NULL, false, NULL, false, &sc->cover_ix, &sc->cover_n) || sc->cover_n != n) return false;
    const Row *last = t->rows.items[sc->cover_ix[desc ? n - (size_t)keep : (size_t)keep - 1]]; /* its equals are read, too */
    if (!colidx_equal(t, col, last->vals[col], sc->ctx->arena, &run, &nrun) || ((size_t)keep + nrun) > n / 16) return false;
    if (!found_soon(sc, t, desc, keep)) return false;
    sc->cover_src = k;
    sc->rev0 = desc;
    sc->outer = NULL;
    sc->order_col = col;
    return true;
}
