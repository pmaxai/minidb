/* Scans that read only an index's columns, in SQLite's order: see scan_covering in exec_int.h. */
#include "select_int.h"
#include "access_int.h"
#include "colindex.h"
#include "xvals.h"
#include "labels.h"
#include "narrow_int.h"

#include <string.h>

/* SQLite reads a table by an index that finds the rows WHERE asks for, that
 * gives the order asked for, or that holds every column the query reads, so
 * rows come in that index's order (forwards or backwards) and stay in it
 * where ORDER BY has ties; so do ours. Which index: joincost.c. */
void scan_by_key(Scan *sc, const TableKey *k) {
    const Table *t = sc->sl->src[0].t;
    const size_t n = sc->ix ? sc->ix_n : sc->end - sc->next;
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof *pos * (n + 1));
    for (size_t i = 0; i < n; i++) pos[i] = sc->ix ? sc->ix[i] : (uint32_t)(sc->next + i);
    rows_by_key(t, k, pos, n);
    sc->ix = pos;
    sc->ix_n = n;
    sc->ix_key = NULL;
    sc->ix_neq = 0;
    sc->xp = NULL;
    sc->next = 0;
}

/* Is walking k the same as walking our index on its first column? Those
 * are ascending in BINARY order. */
static bool plain_walk(Table *t, const TableKey *k) {
    if (k->path || labels_forward(t, k)) return false;
    for (int i = 0; i < k->n; i++) {
        if (key_coll(t, k, i) || (k->desc && k->desc[i])) return false;
    }
    int nkey;
    colidx_build_now(t, k->cols[0]);
    const int *key = colidx_key(t, k->cols[0], &nkey);
    return key && nkey == k->n && memcmp(key, k->cols, sizeof(int) * (size_t)nkey) == 0;
}

void scan_by_rowid(Scan *sc) {
    uint32_t *pos = arena_alloc_raw(sc->ctx->arena, sizeof *pos * (sc->ix_n + 1));
    memcpy(pos, sc->ix, sizeof *pos * sc->ix_n);
    u32_sort(pos, sc->ix_n);
    sc->ix = pos;
    sc->ix_key = NULL;
    sc->ix_neq = 0;
    sc->xp = NULL;
    sc->next = 0;
}

enum { SMALL = 4096 }; /* rows: larger tables are read in whatever order is fast */

/* Does index k have the rows by their rowids? */
static bool rowids(const Table *t, const TableKey *k) { return t->ipk >= 0 && k->cols[0] == t->ipk && !(k->desc && k->desc[0]); }

static void one_table(Scan *sc, Table *t, const Select *s) {
    const size_t n = sc->ix ? sc->ix_n : sc->narrowed ? sc->end - sc->next : t->rows.len;
    if (n < 2 || t->stream || t->gen) return;
    const RowOrder o = access_row_order(sc, s->where);
    sc->loops_asked = o.asked;
    if (sc->failed || o.how == ROWS_AS_THEY_ARE) return;
    sc->picked = false; /* (this index is to stay: scan_order_index) */
    sc->planned = true;
    if (o.how == ROWS_BY_SIDES) {
        if (o.sides) scan_by_sides(sc, s, o.sides, where_without(sc->ctx->arena, s->where, o.sides));
        return;
    }
    if (o.how == ROWS_BY_ROWID || rowids(t, o.key)) {
        if (sc->ix) scan_by_rowid(sc); /* (backwards: presorted_scan) */
        sc->by_rowids = true;
        return;
    }
    const bool plain = plain_walk(t, o.key), walked = !sc->narrowed;
    if (plain && !o.finds && sc->narrowed && n * 16 > t->rows.len) { /* (in that order from the start: a LIMIT may stop early) */
        sc->ix = NULL;
        sc->ix_n = sc->next = 0;
        sc->ix_key = NULL;
        sc->ix_neq = 0;
        sc->xp = NULL;
        sc->narrowed = sc->exact = false;
    }
    if (plain && sc->ix_key && sc->ix_nkey == o.key->n && memcmp(sc->ix_key, o.key->cols, sizeof(int) * (size_t)o.key->n) == 0) {
        /* (found by it: they are) */
    } else if (!sc->narrowed) {
        if (plain) {
            if (!scan_index_order(sc, o.key->cols[0])) return;
        } else {
            sc->ix = key_order(sc->ctx->arena, t, o.key);
            sc->ix_n = n;
            sc->ix_key = NULL;
            sc->ix_neq = 0; /* (not in BINARY order: no ORDER BY from it) */
            sc->next = 0;
            sc->narrowed = true;
        }
    } else {
        scan_by_key(sc, o.key);
    }
    if (o.back) scan_reverse(sc);
    if ((!o.finds || walked) && !o.key->path) sc->order_col = o.key->cols[0]; /* (for EXPLAIN) */
    sc->covering = o.covers;
    sc->as_asked = o.sorted;
    sc->by_plan = true;
}

/* RIGHT and FULL JOIN: SQLite goes through the table once more for the rows
 * without a partner, by what WHERE says of it alone, or an index that has all. */
static void unmatched_order(Scan *sc, const Select *s) {
    const int k = sc->sl->n - 1;
    Table *t = sc->sl->src[k].t;
    if (t->rows.len < 2 || t->rows.len > SMALL || t->origin || t->gen || t->stream || t->fts) return;
    Arena *a = sc->ctx->arena;
    Scan *one = access_alone(sc, k);
    one->ctx->sel = NULL;
    const Expr *w[AND_TERMS];
    Expr *own = NULL;
    const int n = s->where ? narrow_terms(s->where, w, 0) : 0;
    for (int i = 0; i < n; i++) {
        if (w[i]->konst || !access_local_to(sc->sl, k, w[i])) continue;
        Expr *x = access_rebased(a, w[i], &sc->sl->src[k]);
        if (!own) own = x;
        else own = memcpy(arena_alloc(a, sizeof *own), &(Expr){.kind = EX_BINARY, .op = OP_AND, .a = own, .b = x, .off = x->off, .end = x->end}, sizeof *own);
    }
    const RowOrder o = access_row_order(one, own);
    if (one->failed || o.how != ROWS_BY_INDEX) return;
    uint32_t *at = arena_alloc_raw(a, sizeof *at * t->rows.len);
    memcpy(at, key_order(a, t, o.key), sizeof *at * t->rows.len);
    for (size_t i = 0, j = t->rows.len - 1; o.back && i < j; i++, j--) {
        const uint32_t was = at[i];
        at[i] = at[j];
        at[j] = was;
    }
    sc->rj_ix = at;
}

void scan_covering(Scan *sc, const Select *s) {
    const SourceList *sl = sc->sl;
    if (sc->done || sc->failed || !sl->n || s->from != sc->items) return;
    if (sc->rj) unmatched_order(sc, s);
    const int src = sc->ord ? sc->ord[0] : 0; /* the outermost table */
    const TableKey *k = sc->walk;
    if (sl->n > 1 && sc->sides) {
        join_by_sides(sc, src, s);
        return;
    }
    if (sl->n > 1 && sc->by_key && sc->by_key[src]) k = sc->by_key[src];
    if (sl->n > 1 && k && sc->outer && sc->outer->narrowed && sl->src[src].t->rows.len <= SMALL && !rowids(sl->src[src].t, k)) { /* (found by an index, but in its order) */
        if (!sc->outer->ix || !rows_in_key_order(sl->src[src].t, k, sc->outer->ix, sc->outer->ix_n)) scan_by_key(sc->outer, k);
        if (sc->walk_back) scan_reverse(sc->outer);
        return;
    }
    if (sl->n > 1 && sc->by_rowids && sc->outer && sc->outer->ix && sl->src[src].t->rows.len <= SMALL) scan_by_rowid(sc->outer);
    if (sl->n > 1 && (!k || !access_level_scans(sc, src))) return;
    Table *t = sl->src[src].t;
    if (t->fts || t->auto_index || t->origin || t->rows.len < 2 || t->rows.len > SMALL) return;
    if (sl->n == 1) {
        one_table(sc, t, s);
        return;
    }
    if (rowids(t, k) || (t->norowid && k->primary)) return; /* (the rows are in this order) */
    if (!plain_walk(t, k)) sc->cover_ix = key_order(sc->ctx->arena, t, k);
    else if (!colidx_range(t, k->cols[0], NULL, false, NULL, false, sc->ctx->arena, &sc->cover_ix, &sc->cover_n) || sc->cover_n != t->rows.len) return;
    sc->cover_n = t->rows.len;
    sc->cover_src = src;
    sc->rev0 = sc->walk_back;
    sc->outer = NULL; /* (it only had terms on column copies) */
    if (!k->path) sc->order_col = k->cols[0]; /* (for EXPLAIN) */
    sc->covering = true;
}

void join_walk_by_key(Scan *sc) {
    enum { MANY = 8 * LARGE_TABLE_ROWS };
    const SourceList *sl = sc->sl;
    if (sl->n < 2 || !sc->paths || !sc->any_order || sc->done || sc->failed || sc->rj || sc->semi_ix || sc->cover_src >= 0 || sc->walk_back) return;
    const int src = sc->ord ? sc->ord[0] : 0, next = sc->ord ? sc->ord[1] : 1;
    const LevelPath *p = &sc->paths[next];
    Table *t = sl->src[src].t;
    if (p->kind != LP_INDEX || !p->keyed || !access_level_scans(sc, src) || t->rows.len < MANY || sl->src[next].t->rows.len < MANY || t->origin || t->stream || t->gen) return;
    const Expr *by = keyed_level_first(p->keyed);
    const int col = by ? access_level_col(sl, src, by) : -1;
    const TableKey *k = col >= 0 && col < t->ncols && col != t->ipk ? colidx_of(t, col) : NULL;
    if (!k || !colidx_built(t, k)) return;
    if (sc->outer && (sc->outer->narrowed || !sc->own || own_passing(sc, t, sc->own) < 0.25)) return;
    if (!colidx_range(t, col, NULL, false, NULL, false, sc->ctx->arena, &sc->cover_ix, &sc->cover_n) || sc->cover_n != t->rows.len) return;
    sc->cover_src = src;
    sc->rev0 = false;
    sc->outer = NULL;
    sc->order_col = col;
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

/* The outermost table's rows by an index on e that its own conditions
 * select: a partial one, or one that holds more of them. */
static bool outer_walk(Scan *sc, int k, const Expr *e, bool desc) {
    Scan *o = sc->outer ? sc->outer : sc->own || !e->coll ? NULL : access_alone(sc, k); /* (no conditions: an index with its collation) */
    if (!o || o->reverse) return false;
    const Expr *by = access_rebased(sc->ctx->arena, e, &sc->sl->src[k]);
    const Table *t = sc->sl->src[k].t;
    const Scan was = *o;
    if (!scan_order_index(o, sc->own, &by, 1, true)) return false;
    /* (a small table: rows with one value are to come as from SQLite's index, or, if it uses none, by rowid) */
    if (t->rows.len <= SMALL && (sc->walk ? !rows_in_key_order(t, sc->walk, o->ix, o->ix_n) : (o->xp ? o->xp->n : o->ix_nkey) > o->ix_neq + 1)) {
        *o = was;
        return false;
    }
    if (desc) scan_reverse(o);
    sc->outer = o;
    return true;
}

/* ORDER BY an indexed column of the outermost table with a LIMIT: rows are
 * read in the index's order, all over memory, which pays for a small part. */
bool scan_walk_for(Scan *sc, int k, const Expr *e, bool desc, int64_t keep) {
    Table *t = sc->sl->src[k].t;
    const int col = access_level_col(sc->sl, k, e);
    if (t->rows.len <= SMALL && sc->by_key && sc->by_key[k]) { /* (in the order of SQLite's index already, which equal values show: scan_covering) */
        const TableKey *w = sc->by_key[k];
        const Scan *o = sc->outer;
        return o && o->ix && w->cols[0] == col && !e->coll && !key_coll(t, w, 0) && (w->desc && w->desc[0]) == (desc != o->reverse) && rows_in_key_order(t, w, o->ix, o->ix_n);
    }
    if (desc && t->rows.len <= SMALL && !(sc->walk && sc->walk->cols[0] == col)) return false; /* (SQLite has no index and sorts: equal ones stay in order) */
    if (sc->outer && sc->outer->ix) { /* a range of that index */
        if (e->coll || !scan_sorted_by(sc->outer, &col, 1)) return outer_walk(sc, k, e, desc);
        if (desc) scan_reverse(sc->outer);
        return true;
    }
    if (outer_walk(sc, k, e, desc)) return true;
    if (e->coll) return false;
    const size_t n = t->rows.len;
    if (!sc->walk || sc->walk->cols[0] != col || !colidx_of(t, col) || (uint64_t)keep > n / 16 || n < 1024) return false;
    const uint32_t *run;
    size_t nrun = 0;
    if (!colidx_range(t, col, NULL, false, NULL, false, sc->ctx->arena, &sc->cover_ix, &sc->cover_n) || sc->cover_n != n) return false;
    const Row *last = t->rows.items[sc->cover_ix[desc ? n - (size_t)keep : (size_t)keep - 1]]; /* its equals are read, too */
    if (!colidx_equal(t, col, last->vals[col], sc->ctx->arena, &run, &nrun) || ((size_t)keep + nrun) > n / 16) return false;
    if (!found_soon(sc, t, desc, keep)) return false;
    sc->cover_src = k;
    sc->rev0 = desc;
    sc->outer = NULL;
    sc->order_col = col;
    return true;
}

/* The columns of the one table that e reads (a subquery in it that is not
 * bound, or reads too much to list it: all). */
static void mark_columns(const Expr *e, bool *used, int ncols) {
    if (!e) return;
    const bool known = e->sub && e->sub->ran && !e->sub->no_memo;
    if (e->sub && !known) memset(used, true, (size_t)ncols);
    for (int i = 0; known && i < e->sub->nouter; i++) mark_columns(e->sub->outer[i], used, ncols);
    if (e->kind == EX_COLUMN && !e->depth && e->col < ncols) used[e->col] = true;
    mark_columns(e->a, used, ncols);
    mark_columns(e->b, used, ncols);
    mark_columns(e->c, used, ncols);
    for (int i = 0; i < e->nargs; i++) mark_columns(e->args[i], used, ncols);
}

void change_order(EvalCtx *ctx, const SourceList *sl, const Expr *where, size_t *pos, size_t n, const int **key, int *nkey) {
    const Table *t = sl->src[0].t;
    if (n < 2 || t->rows.len > SMALL) return;
    Source src = sl->src[0];
    src.used = arena_alloc(ctx->arena, (size_t)t->ncols + 1);
    mark_columns(where, src.used, t->ncols); /* (SQLite does not count what SET reads) */
    const SourceList one = {&src, 1, sl->width};
    static const FromItem none;
    Scan sc;
    scan_init(&sc, &one, &none, ctx);
    sc.changes = true;
    Select *was = ctx->sel;
    ctx->sel = NULL;
    const RowOrder o = access_row_order(&sc, where);
    ctx->sel = was;
    if (sc.failed) return;
    uint32_t *at = arena_alloc_raw(ctx->arena, sizeof *at * n);
    for (size_t i = 0; i < n; i++) at[i] = (uint32_t)pos[i];
    const bool by_key = o.how == ROWS_BY_INDEX && !rowids(t, o.key);
    if (by_key) rows_by_key(t, o.key, at, n);
    else u32_sort(at, n);
    for (size_t i = 0; i < n; i++) pos[i] = at[i];
    const bool other = by_key && !(t->norowid && o.key->primary); /* (not the table itself) */
    *key = other ? o.key->cols : NULL;
    *nkey = other ? o.key->n : 0;
    int nx;
    const XPath *x = by_key ? xpaths_of(ctx->db, sl->src[0].t, &nx) : NULL;
    for (int i = 0; x && i < nx; i++) { /* (one on expressions, a partial one: all it is made from) */
        if (!x[i].x || x[i].seq != o.key->seq) continue;
        *key = x[i].reads;
        *nkey = x[i].nreads;
    }
}
