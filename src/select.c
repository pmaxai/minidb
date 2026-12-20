/* SELECT pipeline: see exec_int.h. */
#include "colindex.h"
#include "exec_int.h"
#include "aggregate.h"

#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include <string.h>

static const char *result_name(const ResultCol *rc) {
    if (rc->alias) return rc->alias;
    if (rc->e->kind == EX_COLUMN) return rc->e->name; /* binding set the table's spelling */
    if (rc->e->kind == EX_FTS_AUX && rc->e->fts_fn == FTS_FN_RANK) return "rank"; /* hidden column */
    return rc->text;
}

/* ---- buffered SELECT: DISTINCT and ORDER BY ---- */

typedef struct SortSpec {
    const OrderTerm *terms;
    int n;
} SortSpec;

static int compare_keys(const SortSpec *sp, const Value *a, const Value *b) {
    for (int i = 0; i < sp->n; i++) {
        const OrderTerm *ot = &sp->terms[i];
        bool an = a[i].type == VT_NULL, bn = b[i].type == VT_NULL;
        int c;
        if (an || bn) {
            if (an && bn) continue;
            bool nulls_first = ot->nulls ? ot->nulls == 1 : !ot->desc;
            c = an ? -1 : 1;
            if (!nulls_first) c = -c;
            return c;
        }
        c = value_compare(a[i], b[i]);
        if (c) return ot->desc ? -c : c;
    }
    return 0;
}

/* Stable merge sort (keeps insertion order for equal keys). */
static void merge_sort(SortRow *v, SortRow *tmp, size_t n, const SortSpec *sp) {
    if (n < 2) return;
    size_t h = n / 2;
    merge_sort(v, tmp, h, sp);
    merge_sort(v + h, tmp, n - h, sp);
    size_t i = 0, j = h, k = 0;
    while (i < h && j < n) {
        if (compare_keys(sp, v[j].keys, v[i].keys) < 0) tmp[k++] = v[j++];
        else tmp[k++] = v[i++];
    }
    while (i < h) tmp[k++] = v[i++];
    while (j < n) tmp[k++] = v[j++];
    memcpy(v, tmp, n * sizeof(SortRow));
}

void sort_rows(SortRow *rows, size_t n, const OrderTerm *terms, int nterms) {
    if (n < 2) return;
    SortSpec sp = {terms, nterms};
    SortRow *tmp = xmalloc(sizeof(SortRow) * n);
    merge_sort(rows, tmp, n, &sp);
    free(tmp);
}

/* Serializes a row so that rows equal for DISTINCT give equal bytes. */
void distinct_key(StrBuf *sb, const Value *vals, int n) {
    sb_clear(sb);
    for (int i = 0; i < n; i++) {
        Value v = vals[i];
        if (v.type == VT_REAL && v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0 &&
            (double)(int64_t)v.u.r == v.u.r) {
            v = v_int((int64_t)v.u.r);
        }
        char tag = "nirtbv"[v.type];
        sb_putc(sb, tag);
        switch (v.type) {
        case VT_NULL: break;
        case VT_INT: sb_append(sb, (const char *)&v.u.i, 8); break;
        case VT_REAL: sb_append(sb, (const char *)&v.u.r, 8); break;
        case VT_TEXT:
        case VT_BLOB:
            sb_append(sb, (const char *)&v.n, 4);
            sb_append(sb, v.u.s, v.n);
            break;
        case VT_VECTOR:
            sb_append(sb, (const char *)&v.n, 4);
            sb_append(sb, (const char *)v.u.v, (size_t)v.n * sizeof(float));
            break;
        }
    }
}

bool term_number(const Expr *e, int64_t *n) {
    if (e->kind == EX_UNARY && (e->op == OP_POS || e->op == OP_NEG) && e->a && term_number(e->a, n)) {
        if (e->op == OP_NEG) *n = -*n;
        return true;
    }
    if (e->kind != EX_LITERAL || e->lit.type != VT_INT || e->truefalse) return false;
    if (e->lit.u.i < INT32_MIN || e->lit.u.i > INT32_MAX) return false;
    *n = e->lit.u.i;
    return true;
}


/* ORDER BY terms that are a column number or a result alias refer to a
 * result column (index >= 0); others are evaluated on the source row. */
static bool resolve_order(const Select *s, const BindScope *base, const ResultCol *rcs, int ncols,
                          int *ref, DbError *err) {
    for (int i = 0; i < s->norder; i++) {
        Expr *e = s->order[i].e;
        ref[i] = -1;
        int64_t num;
        if (term_number(e, &num)) {
            if (num < 1 || num > ncols) {
                return db_error(err, "syntax_error", e->off,
                                "%d%s ORDER BY term out of range - should be between 1 and %d", i + 1, nth(i), ncols);
            }
            ref[i] = (int)num - 1;
            continue;
        }
        if (e->kind == EX_COLUMN && !e->table) {
            for (int c = 0; c < ncols; c++) {
                const char *al = rcs[c].alias;
                if (al && ascii_casecmp_n(al, strlen(al), e->name, strlen(e->name)) == 0) {
                    ref[i] = c;
                    break;
                }
            }
            if (ref[i] >= 0) continue;
        }
        /* inside an expression, a name that is no column may be a result
         * alias (SQLite: ORDER BY y * -1 with … AS y) */
        BindScope scope = *base;
        scope.aliases = rcs;
        scope.nalias = ncols;
        if (!bind_scoped(e, &scope, err)) return false;
    }
    return true;
}

/* Collects result rows for DISTINCT / ORDER BY / grouped queries, then
 * sorts and prints them. */
typedef struct Collector {
    Select *s;
    ResultCol *rcs;
    int ncols;
    int *ref;
    EvalCtx *ctx;
    VEC(SortRow) rows;
    HashMap seen;
    IntSet iseen; /* DISTINCT of one column: its integers (and reals holding one) */
    BytesSet tseen; /* … its texts (bytes in rows or the statement arena) */
    StrBuf key;
    /* ORDER BY … LIMIT without DISTINCT: keep only the best k rows in a
     * max-heap (worst on top), ties broken by arrival order (seq), which
     * gives the same rows and order as a stable sort of all rows */
    size_t k;              /* 0 = collect everything */
    VEC(size_t) seqs;      /* parallel to rows when k > 0 */
    size_t seq;
} Collector;

static void collector_init(Collector *c, Select *s, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                           int64_t limit, int64_t offset) {
    memset(c, 0, sizeof *c);
    c->s = s;
    c->rcs = rcs;
    c->ncols = ncols;
    c->ref = ref;
    c->ctx = ctx;
    hm_init(&c->seen, false);
    sb_init(&c->key);
    if (s->norder && !s->distinct && limit >= 0 && offset >= 0 && limit < 1000000 && offset < 1000000) {
        c->k = (size_t)(limit + offset);
    }
}

static void collector_free(Collector *c) {
    vec_free(&c->rows);
    vec_free(&c->seqs);
    hm_free(&c->seen);
    intset_free(&c->iseen);
    bytesset_free(&c->tseen);
    sb_free(&c->key);
}

/* Heap order: is row i worse than row j (later in the sorted output)? */
static bool heap_worse(const Collector *c, const SortSpec *sp, size_t i, size_t j) {
    int r = compare_keys(sp, c->rows.items[i].keys, c->rows.items[j].keys);
    return r > 0 || (r == 0 && c->seqs.items[i] > c->seqs.items[j]);
}

static void heap_swap(Collector *c, size_t i, size_t j) {
    SortRow t = c->rows.items[i];
    c->rows.items[i] = c->rows.items[j];
    c->rows.items[j] = t;
    size_t q = c->seqs.items[i];
    c->seqs.items[i] = c->seqs.items[j];
    c->seqs.items[j] = q;
}

static void heap_down(Collector *c, const SortSpec *sp, size_t i, size_t n) {
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < n && heap_worse(c, sp, l, m)) m = l;
        if (r < n && heap_worse(c, sp, r, m)) m = r;
        if (m == i) return;
        heap_swap(c, i, m);
        i = m;
    }
}

static void heap_add(Collector *c, SortRow sr) {
    SortSpec sp = {c->s->order, c->s->norder};
    size_t seq = c->seq++;
    if (c->rows.len == c->k) {
        /* full: the new row (latest seq) must beat the worst on top */
        if (compare_keys(&sp, sr.keys, c->rows.items[0].keys) >= 0) return;
        c->rows.items[0] = sr;
        c->seqs.items[0] = seq;
        heap_down(c, &sp, 0, c->rows.len);
        return;
    }
    vec_push(&c->rows, sr);
    vec_push(&c->seqs, seq);
    for (size_t i = c->rows.len - 1; i > 0 && heap_worse(c, &sp, i, (i - 1) / 2); i = (i - 1) / 2) {
        heap_swap(c, i, (i - 1) / 2);
    }
}

/* Heap → sorted order: repeatedly move the worst row to the end. */
static void heap_sort_out(Collector *c) {
    SortSpec sp = {c->s->order, c->s->norder};
    for (size_t n = c->rows.len; n > 1; n--) {
        heap_swap(c, 0, n - 1);
        heap_down(c, &sp, 0, n - 1);
    }
}

/* Evaluates the result columns and sort keys for the current row. */
static bool collect_row(Collector *c) {
    Arena *a = c->ctx->arena;
    SortRow sr;
    sr.vals = arena_alloc_raw(a, sizeof(Value) * (size_t)(c->ncols + 1));
    for (int i = 0; i < c->ncols; i++) {
        if (!eval_expr(c->ctx, c->rcs[i].e, &sr.vals[i])) return false;
    }
    int64_t ik;
    if (c->s->distinct && c->ncols == 1 &&
        intset_key(sr.vals[0].type == VT_INT, sr.vals[0].u.i, sr.vals[0].type == VT_REAL, sr.vals[0].u.r, &ik)) {
        if (!intset_add(&c->iseen, ik)) return true; /* (one column: integers never meet the byte keys) */
    } else if (c->s->distinct && c->ncols == 1 && sr.vals[0].type == VT_TEXT) {
        if (!bytesset_add(&c->tseen, sr.vals[0].u.s, sr.vals[0].n)) return true;
    } else if (c->s->distinct) {
        distinct_key(&c->key, sr.vals, c->ncols);
        if (hm_get(&c->seen, c->key.buf, c->key.len, NULL)) return true;
        hm_put(&c->seen, c->key.buf, c->key.len, NULL);
    }
    sr.keys = arena_alloc_raw(a, sizeof(Value) * (size_t)(c->s->norder + 1));
    for (int i = 0; i < c->s->norder; i++) {
        if (c->ref[i] >= 0) sr.keys[i] = sr.vals[c->ref[i]];
        else if (!eval_expr(c->ctx, c->s->order[i].e, &sr.keys[i])) return false;
    }
    if (c->k) heap_add(c, sr);
    else vec_push(&c->rows, sr);
    return true;
}

static bool collector_finish(Collector *c, int64_t limit, int64_t offset, RowSink *sink) {
    if (c->k) heap_sort_out(c);
    else if (c->s->norder && c->rows.len > 1) sort_rows(c->rows.items, c->rows.len, c->s->order, c->s->norder);
    int64_t produced = 0;
    for (size_t i = (size_t)offset; i < c->rows.len && limit != 0; i++) {
        if (!sink->row(sink, c->rows.items[i].vals)) return false;
        if (limit > 0 && ++produced >= limit) break;
    }
    return true;
}

static bool where_ok(EvalCtx *ctx, Expr *where, bool *keep) {
    *keep = true;
    if (!where) return true;
    Value w;
    if (!eval_expr(ctx, where, &w)) return false;
    *keep = value_truth(w) == 1;
    return true;
}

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
void scan_covering(Scan *sc, const Select *s) {
    const SourceList *sl = sc->sl;
    if (sc->done || sl->n == 0 || sl->n > 4) return;
    int src = sl->n == 1 ? 0 : sc->ord ? sc->ord[0] : 0; /* the outermost table */
    if (sl->n == 1 ? sc->narrowed : (!access_level_scans(sc, src) || sc->items[0].sub)) return;
    Table *t = sl->src[src].t;
    if (t->fts || t->auto_index || t->rows.len < 2 || t->rows.len > 4096) return;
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
    sc->order_col = col; /* (for EXPLAIN) */
    sc->covering = true;
}

/* Some ORDER BY term is DESC. */
static bool any_desc(const Select *s) {
    for (int i = 0; i < s->norder; i++) {
        if (s->order[i].desc) return true;
    }
    return false;
}

/* WHERE (its AND chain) holds `col = constant`: the one table's column col
 * has one value in every row found, so an ORDER BY term on it orders
 * nothing (SQLite drops such terms, which also decides which way it walks
 * an index). */
static bool fixed_col(const Expr *w, int col) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return fixed_col(w->a, col) || fixed_col(w->b, col);
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    const Expr *a = w->a, *b = w->b;
    return (a->kind == EX_COLUMN && a->depth == 0 && a->col == col && b->konst) ||
           (b->kind == EX_COLUMN && b->depth == 0 && b->col == col && a->konst);
}

/* Whether a one-table scan yields its rows in ORDER BY order (terms on
 * columns WHERE fixes left out): ascending terms (NULLs first) on plain
 * columns that match the scan's index order (index columns, then rowid)
 * or rowid order; or DESC terms only, the scan then running backwards
 * (Scan.reverse), so ties come last rowid first, as from SQLite walking
 * an index backwards (with NULLS FIRST the reversed rows are still sorted:
 * false). An unnarrowed scan is switched to the order of an index on the
 * first term when that makes it presorted. Ties then arrive in the order
 * the collector keeps them. */
static bool presorted_scan(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, Scan *sc,
                           EvalCtx *ctx) {
    if (s->distinct || s->norder == 0 || sl->n != 1) return false;
    int *cols = arena_alloc(ctx->arena, sizeof(int) * (size_t)s->norder);
    int n = 0, ndesc = 0, nfirst = 0;
    for (int i = 0; i < s->norder; i++) {
        const Expr *e = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e;
        if (!e || e->kind != EX_COLUMN || e->depth != 0) return false;
        if (fixed_col(s->where, e->col)) continue;
        if (s->order[i].desc) {
            ndesc++;
            nfirst += s->order[i].nulls == 1;
        } else if (s->order[i].nulls == 2) {
            return false;
        }
        cols[n++] = e->col;
    }
    if (n == 0) return true; /* every term fixed: any order is sorted */
    if (ndesc && ndesc != n) return false;
    Table *t = sl->src[0].t;
    /* a DESC walk needs the index now (its tie order is SQLite's) */
    if (ndesc && !sc->narrowed && cols[0] >= 0 && cols[0] != t->ipk && colidx_covers(t, cols[0])) {
        colidx_build_now(t, cols[0]);
    }
    if (!sc->narrowed && scan_index_order(sc, cols[0]) && !scan_sorted_by(sc, cols, n)) {
        sc->ix = NULL; /* back to a plain scan */
        sc->ix_n = 0;
        sc->ix_key = NULL;
        sc->narrowed = false;
        sc->order_col = -1;
    }
    if (!scan_sorted_by(sc, cols, n)) return false;
    if (ndesc) scan_reverse(sc);
    return nfirst == 0;
}

/* Rows of a SELECT whose result (or ORDER BY) calls embed(): they wait in
 * batches so that their texts are computed together on all cores
 * (EmbedBatch: ~2.5x one text at a time), then go on one by one. Table
 * rows are kept by pointer, join rows copied. */
enum { EMBED_ROWS = 64 };
typedef struct EmbedRows {
    bool on;
    int width; /* > 0: join rows (copied) */
    int n;
    const Value *row[EMBED_ROWS];
    int64_t rowid[EMBED_ROWS];
    Value *copies;
} EmbedRows;

static void er_init(EmbedRows *er, const Select *s, const SourceList *sl, const ResultCol *rcs, int ncols,
                    bool order, EvalCtx *ctx) {
    memset(er, 0, sizeof *er);
    for (int i = 0; i < ncols && !er->on; i++) er->on = embed_calls_in(rcs[i].e);
    for (int i = 0; order && i < s->norder && !er->on; i++) er->on = embed_calls_in(s->order[i].e);
    if (!er->on) return;
    er->width = sl->n > 1 ? sl->width : 0;
    if (er->width) er->copies = arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)er->width * EMBED_ROWS);
}

static void er_push(EmbedRows *er, const EvalCtx *ctx) {
    const Value *r = ctx->row;
    if (er->width && r) {
        Value *c = er->copies + (size_t)er->n * (size_t)er->width;
        memcpy(c, r, sizeof(Value) * (size_t)er->width);
        r = c;
    }
    er->row[er->n] = r;
    er->rowid[er->n++] = ctx->rowid;
}

/* The queued rows' embed() texts at once, then fn(ud) for each row with
 * ctx on it. */
static bool er_flush(EmbedRows *er, const Select *s, const ResultCol *rcs, int ncols, bool order, EvalCtx *ctx,
                     bool (*fn)(void *), void *ud) {
    if (!er->n) return true;
    EmbedBatch eb = {0};
    for (int r = 0; r < er->n; r++) {
        ctx->row = er->row[r];
        ctx->rowid = er->rowid[r];
        for (int i = 0; i < ncols; i++) embed_batch_add(&eb, ctx, rcs[i].e);
        for (int i = 0; order && i < s->norder; i++) embed_batch_add(&eb, ctx, s->order[i].e);
    }
    embed_batch_run(&eb);
    bool ok = true;
    for (int r = 0; r < er->n && ok; r++) {
        ctx->row = er->row[r];
        ctx->rowid = er->rowid[r];
        ok = fn(ud);
    }
    embed_batch_forget(&eb);
    er->n = 0;
    return ok;
}

static bool collect_one(void *ud) { return collect_row(ud); }

/* A streaming SELECT's row: the result values to the sink. */
typedef struct EmitRow {
    EvalCtx *ctx;
    const ResultCol *rcs;
    int ncols;
    Value *row;
    RowSink *sink;
} EmitRow;

static bool emit_one(void *ud) {
    EmitRow *em = ud;
    for (int i = 0; i < em->ncols; i++) {
        if (!eval_expr(em->ctx, em->rcs[i].e, &em->row[i])) return false;
    }
    return em->sink->row(em->sink, em->row);
}

static bool select_buffered(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                            int64_t limit, int64_t offset, RowSink *sink) {
    Collector c;
    collector_init(&c, s, rcs, ncols, ref, ctx, limit, offset);
    bool ok = true;
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    scan_narrow(&sc, s->where);
    scan_covering(&sc, s);
    int64_t keep = limit > INT64_MAX - offset ? INT64_MAX : limit + offset; /* LIMIT 9223372036854775807 OFFSET 3 */
    if (limit >= 0 && !scan_rank_topk(&sc, s, rcs, ref, keep)) ok = false;
    if (ok && limit >= 0 && !scan_vec_topk(&sc, s, rcs, ref, keep)) ok = false;
    if (ok && limit >= 0 && !scan_col_topk(&sc, s, rcs, ref, keep)) ok = false;
    /* DESC also without LIMIT: ties then come as from SQLite's index walk */
    bool presorted = ok && (limit >= 0 || any_desc(s)) && presorted_scan(s, sl, rcs, ref, &sc, ctx);
    if (s->distinct) plan_note(ctx->db, "USE TEMP B-TREE FOR DISTINCT");
    if (s->norder && !presorted) plan_note(ctx->db, "USE TEMP B-TREE FOR ORDER BY");
    int64_t kept = 0;
    EmbedRows er;
    er_init(&er, s, sl, rcs, ncols, true, ctx);
    while (ok && scan_next(&sc, &ok)) {
        bool keep = true;
        if (!sc.exact) ok = where_ok(ctx, s->where, &keep);
        if (ok && keep) {
            if (er.on) {
                er_push(&er, ctx);
                if (er.n == EMBED_ROWS) ok = er_flush(&er, s, rcs, ncols, true, ctx, collect_one, &c);
            } else {
                ok = collect_row(&c);
            }
            /* rows arrive in ORDER BY order: the first offset + limit are the answer */
            if (presorted && limit >= 0 && ++kept - offset >= limit) break;
        }
    }
    if (ok) ok = er_flush(&er, s, rcs, ncols, true, ctx, collect_one, &c);
    if (ok) ok = collector_finish(&c, limit, offset, sink);
    collector_free(&c);
    return ok;
}

/* ---- window functions (row_number, rank, dense_rank, percent_rank,
 * cume_dist, ntile) ----
 * All rows passing WHERE are kept (table rows by pointer, join rows
 * copied). As in SQLite, windows are done from the last to the first,
 * each a stable sort (PARTITION BY, ORDER BY) of the order the previous
 * one left (at first arrival order); the numbers are written per row, and
 * the rows go through the usual collector in the final order (the first
 * window's) with ctx->win_vals set. */

typedef VEC(Expr *) ExprList;

static void collect_windows(Expr *e, ExprList *out) {
    if (!e) return;
    if (e->kind == EX_FUNC && e->win) {
        e->win_slot = (int)out->len + 1;
        vec_push(out, e);
        return;
    }
    collect_windows(e->a, out);
    collect_windows(e->b, out);
    collect_windows(e->c, out);
    for (int i = 0; i < e->nargs; i++) collect_windows(e->args[i], out);
}

typedef struct WinSort {
    const Value *const *keys; /* per row: partition keys then order keys */
    SortSpec sp;
    const size_t *pos;        /* per row: place in the current order (ties) */
} WinSort;

static int win_cmp(const void *x, const void *y, void *arg) {
    const WinSort *ws = arg;
    size_t i = *(const size_t *)x, j = *(const size_t *)y;
    int c = compare_keys(&ws->sp, ws->keys[i], ws->keys[j]);
    return c ? c : (ws->pos[i] > ws->pos[j]) - (ws->pos[i] < ws->pos[j]);
}

enum { WK_ROW_NUMBER, WK_RANK, WK_DENSE_RANK, WK_PERCENT_RANK, WK_CUME_DIST, WK_NTILE, WK_LAG, WK_LEAD,
       WK_FIRST_VALUE, WK_LAST_VALUE, WK_NTH_VALUE, WK_AGG };

static int window_kind(const Expr *call) {
    static const char *const names[] = {"row_number", "rank",  "dense_rank",  "percent_rank", "cume_dist", "ntile",
                                        "lag",        "lead",  "first_value", "last_value",   "nth_value"};
    const char *name = call->name;
    for (int i = 0; i < 11; i++) {
        if (ascii_casecmp_n(name, strlen(name), names[i], strlen(names[i])) == 0) return i;
    }
    return aggregate_kind(call) != AGG_NONE ? WK_AGG : WK_ROW_NUMBER;
}

/* One input row of the window step: a scan row, or a group (agg set). */
typedef struct WinRow {
    const Value *row;
    int64_t rowid;
    const Value *agg;
} WinRow;
typedef VEC(WinRow) WinRows;

static void win_set(EvalCtx *ctx, const WinRow *r) {
    ctx->row = r->row;
    ctx->rowid = r->rowid;
    ctx->agg_vals = r->agg;
}

/* lag/lead offset (2nd argument, default 1) of the current row: false
 * when it is NULL or not a whole number (the result is then NULL). */
static bool win_offset(EvalCtx *ctx, const Expr *call, int64_t *off, bool *ok) {
    *off = 1;
    if (call->nargs < 2) return true;
    Value v;
    if (!(*ok = eval_expr(ctx, call->args[1], &v))) return false;
    v = value_to_numeric(v);
    if (v.type == VT_INT) *off = v.u.i;
    else if (v.type == VT_REAL && v.u.r == (double)(int64_t)v.u.r) *off = (int64_t)v.u.r;
    else return false;
    return true;
}

/* The value of a value function (lag, lead, first/last/nth_value) for the
 * j-th row of the partition idx[ps..pe), whose peers end at peer_end
 * (frame: partition start to the last peer, as SQLite's default). */
static bool win_value(EvalCtx *ctx, const Expr *call, int kind, const WinRow *rows, const size_t *idx, size_t ps,
                      size_t pe, size_t j, size_t peer_end, Value *out) {
    bool ok = true;
    *out = v_null();
    int64_t at = -1; /* position in idx of the row to read, -1 = none */
    win_set(ctx, &rows[idx[j]]);
    if (kind == WK_LAG || kind == WK_LEAD) {
        int64_t off;
        if (!win_offset(ctx, call, &off, &ok)) return ok;
        int64_t t = (int64_t)j + (kind == WK_LAG ? -off : off);
        if (t >= (int64_t)ps && t < (int64_t)pe) at = t;
        else if (call->nargs > 2) return eval_expr(ctx, call->args[2], out);
    } else if (kind == WK_FIRST_VALUE) {
        at = (int64_t)ps;
    } else if (kind == WK_LAST_VALUE) {
        at = (int64_t)peer_end - 1;
    } else {
        Value n;
        if (!eval_expr(ctx, call->args[1], &n)) return false;
        n = value_to_numeric(n);
        int64_t k = n.type == VT_INT ? n.u.i : n.type == VT_REAL && n.u.r == (double)(int64_t)n.u.r ? (int64_t)n.u.r : 0;
        if (k <= 0) {
            db_error(ctx->err, "syntax_error", call->off, "second argument to nth_value must be a positive integer");
            db_error_hint(ctx->err, "nth_value(x, n) reads the n-th row of the frame; n must be 1 or more");
            return false;
        }
        if (k <= (int64_t)(peer_end - ps)) at = (int64_t)ps + k - 1;
    }
    if (at < 0) return true;
    win_set(ctx, &rows[idx[at]]);
    return eval_expr(ctx, call->args[0], out);
}

/* A frame offset (n PRECEDING / FOLLOWING): a non-negative integer (ROWS,
 * GROUPS) or number (RANGE), as SQLite checks it. */
static bool frame_offset(EvalCtx *ctx, const WindowSpec *win, const Expr *n, bool start, double *out) {
    Value v;
    if (!eval_expr(ctx, n, &v)) return false;
    v = value_to_numeric(v);
    bool range = win->frame == FR_RANGE;
    bool good = (v.type == VT_INT && v.u.i >= 0) ||
                (range && v.type == VT_REAL && v.u.r >= 0) ||
                (!range && v.type == VT_REAL && v.u.r >= 0 && v.u.r == (double)(int64_t)v.u.r);
    if (!good) {
        db_error(ctx->err, "syntax_error", n->off, "frame %s offset must be a non-negative %s", start ? "starting" : "ending",
                 range ? "number" : "integer");
        db_error_hint(ctx->err, "e.g. ROWS BETWEEN 2 PRECEDING AND CURRENT ROW");
        return false;
    }
    *out = v.type == VT_INT ? (double)v.u.i : v.u.r;
    return true;
}

/* Value of a RANGE bound: the first (lo) or one past the last row of the
 * partition idx[ps..pe) whose key is within off of row j's (the single
 * ORDER BY term; NULL keys only reach each other). */
static size_t range_edge(const Value *const *keys, const size_t *idx, size_t ps, size_t pe, size_t j, int col,
                         const OrderTerm *ot, double off, bool lo, bool preceding) {
    bool desc = ot->desc;
    bool nulls_first = ot->nulls ? ot->nulls == 1 : !desc;
    Value kj = keys[idx[j]][col];
    double c = kj.type == VT_INT ? (double)kj.u.i : kj.u.r;
    /* the bound's value: earlier rows (PRECEDING) are smaller ascending */
    double bound = (preceding != desc) ? c - off : c + off;
    for (size_t x = ps; x < pe; x++) {
        Value v = keys[idx[x]][col];
        bool num = v.type == VT_INT || v.type == VT_REAL;
        if (kj.type == VT_NULL) { /* NULL: its peers */
            bool in = v.type == VT_NULL;
            if (lo && in) return x;
            if (!lo && !in && x > j) return x;
            continue;
        }
        double d = !num ? 0 : v.type == VT_INT ? (double)v.u.i : v.u.r;
        /* position of v relative to bound in the window's order */
        int after = num ? (desc ? (d < bound) - (d > bound) : (d > bound) - (d < bound))
                    : v.type == VT_NULL ? (nulls_first ? -1 : 1)
                                        : (desc ? -1 : 1); /* (text and blobs sort after numbers) */
        if (lo && after >= 0) return x;
        if (!lo && after > 0) return x;
    }
    return pe;
}

/* The frames of the partition idx[ps..pe) (sorted by the window's keys):
 * row ps + i's frame is [fs[i], fe[i]), its peers [gs[i], ge[i]).
 * SQLite's default without a frame clause: the partition up to the row's
 * last peer (all of it without ORDER BY). False on a bad offset. */
typedef struct Frames {
    size_t *fs, *fe, *gs, *ge;
    bool grows; /* every frame starts at ps and the ends do not go back */
} Frames;

static bool frame_bounds(EvalCtx *ctx, const WindowSpec *win, const size_t *idx, const Value *const *keys, size_t ps,
                         size_t pe, Frames *f) {
    Arena *a = ctx->arena;
    size_t n = pe - ps;
    SortSpec peers = {win->order, win->norder};
    f->fs = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    f->fe = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    f->gs = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    f->ge = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    size_t *gfirst = arena_alloc_raw(a, sizeof(size_t) * (n + 2)), *gi = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    size_t ng = 0;
    for (size_t j = ps; j < pe;) {
        size_t e = j + 1;
        while (e < pe && compare_keys(&peers, keys[idx[e]] + win->npart, keys[idx[j]] + win->npart) == 0) e++;
        gfirst[ng] = j;
        for (size_t x = j; x < e; x++) f->gs[x - ps] = j, f->ge[x - ps] = e, gi[x - ps] = ng;
        ng++;
        j = e;
    }
    gfirst[ng] = pe;
    double so = 0, eo = 0;
    if ((win->fstart == FB_PRECEDING || win->fstart == FB_FOLLOWING) && !frame_offset(ctx, win, win->fstart_n, true, &so)) {
        return false;
    }
    if ((win->fend == FB_PRECEDING || win->fend == FB_FOLLOWING) && !frame_offset(ctx, win, win->fend_n, false, &eo)) {
        return false;
    }
    int fstart = win->frame ? win->fstart : FB_UNBOUNDED_PRECEDING, fend = win->frame ? win->fend : FB_CURRENT;
    int frame = win->frame ? win->frame : FR_RANGE;
    f->grows = fstart == FB_UNBOUNDED_PRECEDING;
    const OrderTerm *ot = win->norder ? &win->order[0] : NULL;
    for (size_t j = ps; j < pe; j++) {
        size_t i = j - ps, fs = ps, fe = pe;
        int64_t g = (int64_t)gi[i];
        switch (fstart) { /* first row of the frame */
        case FB_UNBOUNDED_PRECEDING: fs = ps; break;
        case FB_CURRENT: fs = frame == FR_ROWS ? j : f->gs[i]; break;
        case FB_PRECEDING:
            if (frame == FR_ROWS) fs = (double)(j - ps) >= so ? j - (size_t)so : ps;
            else if (frame == FR_GROUPS) fs = (double)g >= so ? gfirst[g - (int64_t)so] : ps;
            else fs = range_edge(keys, idx, ps, pe, j, win->npart, ot, so, true, true);
            break;
        default: /* FOLLOWING */
            if (frame == FR_ROWS) fs = (double)(pe - j) > so ? j + (size_t)so : pe;
            else if (frame == FR_GROUPS) fs = (double)(ng - (size_t)g) > so ? gfirst[g + (int64_t)so] : pe;
            else fs = range_edge(keys, idx, ps, pe, j, win->npart, ot, so, true, false);
            break;
        }
        switch (fend) { /* one past the last row */
        case FB_UNBOUNDED_FOLLOWING: fe = pe; break;
        case FB_CURRENT: fe = frame == FR_ROWS ? j + 1 : f->ge[i]; break;
        case FB_FOLLOWING:
            if (frame == FR_ROWS) fe = (double)(pe - j - 1) > eo ? j + 1 + (size_t)eo : pe;
            else if (frame == FR_GROUPS) fe = (double)(ng - 1 - (size_t)g) > eo ? gfirst[g + (int64_t)eo + 1] : pe;
            else fe = range_edge(keys, idx, ps, pe, j, win->npart, ot, eo, false, false);
            break;
        default: /* PRECEDING */
            if (frame == FR_ROWS) fe = (double)(j - ps) >= eo ? j + 1 - (size_t)eo : ps;
            else if (frame == FR_GROUPS) fe = (double)g >= eo ? gfirst[g - (int64_t)eo + 1] : ps;
            else fe = range_edge(keys, idx, ps, pe, j, win->npart, ot, eo, false, true);
            break;
        }
        f->fs[i] = fs;
        f->fe[i] = fe;
        if (i && fe < f->fe[i - 1]) f->grows = false;
    }
    return true;
}

/* Whether row x of the frame is left out for row j (EXCLUDE). */
static bool frame_excluded(const WindowSpec *win, const Frames *f, size_t ps, size_t x, size_t j) {
    if (!win->exclude) return false;
    bool peer = f->gs[x - ps] == f->gs[j - ps];
    return (win->exclude == FX_CURRENT_ROW && x == j) || (win->exclude == FX_GROUP && peer) ||
           (win->exclude == FX_TIES && peer && x != j);
}

/* An aggregate OVER (…) for the partition idx[ps..pe): per row, the
 * aggregate of its frame, into wvals[row * nw + w]. Frames that all start
 * at the partition's start grow one aggregate; others are computed per
 * row. */
static bool win_aggregate(EvalCtx *ctx, const Expr *call, const WindowSpec *win, const WinRow *rows,
                          const size_t *idx, const Value *const *keys, size_t ps, size_t pe, Value *wvals, size_t nw,
                          size_t w) {
    Arena *a = ctx->arena;
    AggKind kind = aggregate_kind(call);
    Frames f;
    if (!frame_bounds(ctx, win, idx, keys, ps, pe, &f)) return false;
    bool grows = f.grows && win->exclude == FX_NO_OTHERS && !call->nagg_order;
    AggState *st = arena_alloc(a, sizeof(AggState));
    size_t added = ps;
    for (size_t j = ps; j < pe; j++) {
        size_t i = j - ps;
        if (!grows) {
            memset(st, 0, sizeof *st);
            added = f.fs[i];
        }
        for (; added < f.fe[i]; added++) {
            if (!grows && frame_excluded(win, &f, ps, added, j)) continue;
            win_set(ctx, &rows[idx[added]]);
            if (!agg_step(st, kind, call, ctx)) return false;
        }
        Value v;
        win_set(ctx, &rows[idx[j]]);
        if (!agg_final(st, kind, call, ctx, &v)) return false;
        if (v.type == VT_TEXT || v.type == VT_BLOB) v = value_copy(a, v); /* (the buffer grows on) */
        wvals[idx[j] * nw + w] = v;
    }
    return true;
}

/* first_value / last_value / nth_value with an explicit frame: the
 * frame's first, last or n-th row (EXCLUDE leaves rows out). */
static bool win_framed_value(EvalCtx *ctx, const Expr *call, int kind, const WindowSpec *win, const WinRow *rows,
                             const size_t *idx, const Value *const *keys, size_t ps, size_t pe, Value *wvals,
                             size_t nw, size_t w) {
    Frames f;
    if (!frame_bounds(ctx, win, idx, keys, ps, pe, &f)) return false;
    for (size_t j = ps; j < pe; j++) {
        size_t i = j - ps;
        int64_t want = 1, at = -1;
        win_set(ctx, &rows[idx[j]]);
        if (kind == WK_NTH_VALUE) {
            Value nv;
            if (!eval_expr(ctx, call->args[1], &nv)) return false;
            nv = value_to_numeric(nv);
            want = nv.type == VT_INT ? nv.u.i : nv.type == VT_REAL && nv.u.r == (double)(int64_t)nv.u.r ? (int64_t)nv.u.r : 0;
            if (want <= 0) {
                db_error(ctx->err, "syntax_error", call->off, "second argument to nth_value must be a positive integer");
                db_error_hint(ctx->err, "nth_value(x, n) reads the n-th row of the frame; n must be 1 or more");
                return false;
            }
        }
        if (kind == WK_LAST_VALUE) {
            for (size_t x = f.fe[i]; x-- > f.fs[i] && at < 0;) {
                if (!frame_excluded(win, &f, ps, x, j)) at = (int64_t)x;
            }
        } else {
            int64_t seen = 0;
            for (size_t x = f.fs[i]; x < f.fe[i] && at < 0; x++) {
                if (!frame_excluded(win, &f, ps, x, j) && ++seen == want) at = (int64_t)x;
            }
        }
        Value v = v_null();
        if (at >= 0) {
            win_set(ctx, &rows[idx[at]]);
            if (!eval_expr(ctx, call->args[0], &v)) return false;
        }
        wvals[idx[j] * nw + w] = v;
    }
    return true;
}

/* Computes the window values of n rows and sends the rows through the
 * collector (ORDER BY, DISTINCT, LIMIT) to sink. */
static bool window_finish(Select *s, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx, ExprList *wins,
                          const WinRow *rows, size_t n, int64_t limit, int64_t offset, RowSink *sink) {
    Arena *a = ctx->arena;
    bool ok = true;
    size_t nw = wins->len;
    Value *wvals = arena_alloc_raw(a, sizeof(Value) * (n * nw + 1));
    size_t *idx = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    const Value **keys = arena_alloc_raw(a, sizeof(Value *) * (n + 1));
    size_t *ord = arena_alloc_raw(a, sizeof(size_t) * (n + 1)), *pos = arena_alloc_raw(a, sizeof(size_t) * (n + 1));
    for (size_t r = 0; r < n; r++) ord[r] = pos[r] = r;
    for (size_t w = nw; ok && w-- > 0;) {
        const WindowSpec *win = wins->items[w]->win;
        int nk = win->npart + win->norder;
        OrderTerm *terms = arena_alloc(a, sizeof(OrderTerm) * (size_t)(nk + 1));
        for (int i = 0; i < win->npart; i++) terms[i].e = win->part[i];
        for (int i = 0; i < win->norder; i++) terms[win->npart + i] = win->order[i];
        for (size_t r = 0; ok && r < n; r++) {
            win_set(ctx, &rows[r]);
            Value *k = arena_alloc_raw(a, sizeof(Value) * (size_t)(nk + 1));
            for (int i = 0; ok && i < nk; i++) ok = eval_expr(ctx, terms[i].e, &k[i]);
            keys[r] = k;
            idx[r] = ord[r];
        }
        if (!ok) break;
        WinSort ws = {keys, {terms, nk}, pos};
        if (n > 1) qsort_r(idx, n, sizeof *idx, win_cmp, &ws);
        const Expr *call = wins->items[w];
        int kind = window_kind(call);
        SortSpec part = {terms, win->npart}, peers = {terms + win->npart, win->norder};
        for (size_t ps = 0, pe; ok && ps < n; ps = pe) {
            /* one partition: idx[ps..pe) */
            for (pe = ps + 1; pe < n && compare_keys(&part, keys[idx[pe]], keys[idx[ps]]) == 0; pe++) {}
            int64_t total = (int64_t)(pe - ps), rank = 0, dense = 0, tiles = 0;
            size_t peer_end = ps;
            if (kind == WK_NTILE) {
                Value t;
                win_set(ctx, &rows[idx[ps]]);
                if (!(ok = eval_expr(ctx, call->args[0], &t))) break;
                Value ti = value_to_numeric(t);
                tiles = ti.type == VT_INT ? ti.u.i : ti.type == VT_REAL ? (int64_t)ti.u.r : 0;
                if (tiles <= 0) {
                    ok = db_error(ctx->err, "syntax_error", call->off, "argument of ntile must be a positive integer");
                    db_error_hint(ctx->err, "ntile(n) splits each partition into n groups; n must be 1 or more");
                    break;
                }
            }
            if (kind == WK_AGG) {
                if (!(ok = win_aggregate(ctx, call, win, rows, idx, keys, ps, pe, wvals, nw, w))) break;
                continue;
            }
            if (win->frame && (kind == WK_FIRST_VALUE || kind == WK_LAST_VALUE || kind == WK_NTH_VALUE)) {
                if (!(ok = win_framed_value(ctx, call, kind, win, rows, idx, keys, ps, pe, wvals, nw, w))) break;
                continue;
            }
            for (size_t j = ps; j < pe; j++) {
                const Value *k = keys[idx[j]] + win->npart;
                int64_t number = (int64_t)(j - ps) + 1;
                if (j == ps || compare_keys(&peers, k, keys[idx[j - 1]] + win->npart) != 0) {
                    rank = number;
                    dense++;
                    for (peer_end = j + 1; peer_end < pe && compare_keys(&peers, keys[idx[peer_end]] + win->npart, k) == 0;
                         peer_end++) {}
                }
                Value v;
                if (kind >= WK_LAG) {
                    if (!(ok = win_value(ctx, call, kind, rows, idx, ps, pe, j, peer_end, &v))) break;
                    wvals[idx[j] * nw + w] = v;
                    continue;
                }
                switch (kind) {
                case WK_ROW_NUMBER: v = v_int(number); break;
                case WK_RANK: v = v_int(rank); break;
                case WK_DENSE_RANK: v = v_int(dense); break;
                case WK_PERCENT_RANK: v = v_real(total > 1 ? (double)(rank - 1) / (double)(total - 1) : 0.0); break;
                case WK_CUME_DIST: v = v_real((double)(peer_end - ps) / (double)total); break;
                default: { /* ntile, as SQLite's: the first total % tiles groups get one row more */
                    int64_t size = total / tiles, row = number - 1;
                    if (size == 0) {
                        v = v_int(number);
                    } else {
                        int64_t large = total - tiles * size, small_from = large * (size + 1);
                        v = v_int(row < small_from ? 1 + row / (size + 1) : 1 + large + (row - small_from) / size);
                    }
                    break;
                }
                }
                wvals[idx[j] * nw + w] = v;
            }
        }
        if (!ok) break;
        for (size_t i = 0; i < n; i++) {
            ord[i] = idx[i];
            pos[idx[i]] = i;
        }
    }
    if (ok) {
        Collector c;
        collector_init(&c, s, rcs, ncols, ref, ctx, limit, offset);
        for (size_t i = 0; ok && i < n; i++) {
            size_t r = ord[i];
            win_set(ctx, &rows[r]);
            ctx->win_vals = wvals + r * nw;
            ok = collect_row(&c);
        }
        ctx->win_vals = NULL;
        ctx->agg_vals = NULL;
        if (ok) ok = collector_finish(&c, limit, offset, sink);
        collector_free(&c);
    }
    ctx->agg_vals = NULL;
    return ok;
}

static bool select_windowed(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                            ExprList *wins, int64_t limit, int64_t offset, RowSink *sink) {
    int width = sl->n > 1 ? sl->width : 0;
    WinRows rows = {0};
    bool ok = true;
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    scan_narrow(&sc, s->where);
    scan_covering(&sc, s);
    while (ok && scan_next(&sc, &ok)) {
        bool keep = true;
        if (!sc.exact) ok = where_ok(ctx, s->where, &keep);
        if (!ok || !keep) continue;
        const Value *r = ctx->row;
        if (width && r) {
            Value *copy = arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)width);
            memcpy(copy, r, sizeof(Value) * (size_t)width);
            r = copy;
        }
        vec_push(&rows, ((WinRow){r, ctx->rowid, NULL}));
    }
    if (ok) ok = window_finish(s, rcs, ncols, ref, ctx, wins, rows.items, rows.len, limit, offset, sink);
    vec_free(&rows);
    return ok;
}

/* ---- GROUP BY and aggregates ---- */

static bool has_aggregate(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC && e->win) {
        for (int i = 0; i < e->win->npart; i++) {
            if (has_aggregate(e->win->part[i])) return true;
        }
        for (int i = 0; i < e->win->norder; i++) {
            if (has_aggregate(e->win->order[i].e)) return true;
        }
        for (int i = 0; i < e->nargs; i++) {
            if (has_aggregate(e->args[i])) return true;
        }
        return false;
    }
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) return true;
    if (has_aggregate(e->a) || has_aggregate(e->b) || has_aggregate(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_aggregate(e->args[i])) return true;
    }
    return false;
}

static void collect_aggs(Expr *e, ExprList *calls) {
    if (!e) return;
    if (e->kind == EX_FUNC && e->win) {
        for (int i = 0; i < e->win->npart; i++) collect_aggs(e->win->part[i], calls);
        for (int i = 0; i < e->win->norder; i++) collect_aggs(e->win->order[i].e, calls);
        for (int i = 0; i < e->nargs; i++) collect_aggs(e->args[i], calls);
        return;
    }
    if (e->kind == EX_FUNC && aggregate_kind(e) != AGG_NONE) {
        vec_push(calls, e);
        e->agg = (int)calls->len;
        return;
    }
    collect_aggs(e->a, calls);
    collect_aggs(e->b, calls);
    collect_aggs(e->c, calls);
    for (int i = 0; i < e->nargs; i++) collect_aggs(e->args[i], calls);
}

typedef struct Group {
    const Value *row;
    Value *buf;   /* copy of the shared wide row (joins) */
    int64_t rowid;
    AggState *states;
    Value *key;   /* the GROUP BY values */
} Group;

/* e reads no column of the query's tables (a constant for the planner). */
static bool no_columns(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_COLUMN || e->sub) return false;
    if (!no_columns(e->a) || !no_columns(e->b) || !no_columns(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!no_columns(e->args[i])) return false;
    }
    return true;
}

/* The column (≥ 0, or -1 the rowid) of e when it is a plain column of the
 * one table; -2 otherwise. */
static int plain_col(const Expr *e, const Table *t) {
    if (e->kind != EX_COLUMN || e->depth != 0) return -2;
    return e->col < 0 || e->col == t->ipk ? -1 : e->col;
}

/* Column c is the rowid or leads an index or key of t. */
static bool col_indexed(const Table *t, int c) {
    if (c < 0) return true;
    for (size_t i = 0; i < t->keys.len; i++) {
        if (t->keys.items[i].cols[0] == c) return true;
    }
    for (size_t i = 0; i < t->indexes.len; i++) {
        if (t->indexes.items[i].cols[0] == c) return true;
    }
    return false;
}

/* WHERE's AND chain, per column (index c + 1, 0 = the rowid): bit 1 an
 * equality or IN list, 2 a lower bound, 4 an upper bound against values
 * that read no column. */
static void where_bounds(const Expr *w, const Table *t, uint8_t *b) {
    if (!w) return;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        where_bounds(w->a, t, b);
        where_bounds(w->b, t, b);
        return;
    }
    if (w->kind == EX_IN && !w->negated && !w->sub) {
        int c = plain_col(w->a, t);
        bool k = true;
        for (int i = 0; i < w->nargs && k; i++) k = no_columns(w->args[i]);
        if (c >= -1 && k) b[c + 1] |= 1;
        return;
    }
    if (w->kind == EX_BETWEEN && !w->negated) {
        int c = plain_col(w->a, t);
        if (c >= -1 && no_columns(w->b) && no_columns(w->c)) b[c + 1] |= 6;
        return;
    }
    if (w->kind != EX_BINARY) return;
    int op = w->op, c = plain_col(w->a, t);
    const Expr *k = w->b;
    if (c < -1) { /* constant op column */
        c = plain_col(w->b, t);
        k = w->a;
        op = op == OP_LT ? OP_GT : op == OP_GT ? OP_LT : op == OP_LE ? OP_GE : op == OP_GE ? OP_LE : op;
    }
    if (c < -1 || !no_columns(k)) return;
    if (op == OP_EQ) b[c + 1] |= 1;
    else if (op == OP_GT || op == OP_GE) b[c + 1] |= 2;
    else if (op == OP_LT || op == OP_LE) b[c + 1] |= 4;
}

/* Whether SQLite would group by walking an index (or the rowid) instead
 * of sorting: one table, GROUP BY one of its columns that is the rowid or
 * leads an index or key. Without statistics SQLite takes WHERE's
 * equality, IN or two-sided range on an indexed column (or the rowid)
 * over that walk (seen with 3.53 at 100 to 100k rows; a one-sided range
 * loses to it): then the groups come from a sorter, unless that column
 * is the GROUP BY column. */
static bool group_by_index(const Select *s, const SourceList *sl, Arena *a) {
    if (sl->n != 1 || s->ngroup != 1) return false;
    const Expr *g = s->group[0];
    if (g->kind != EX_COLUMN || g->depth != 0) return false;
    const Table *t = sl->src[0].t;
    int gc = plain_col(g, t);
    if (gc < -1 || !col_indexed(t, gc)) return false;
    uint8_t *b = arena_alloc(a, (size_t)t->ncols + 1);
    where_bounds(s->where, t, b);
    if ((b[gc + 1] & 1) || (b[gc + 1] & 6) == 6) return true;
    for (int c = -1; c < t->ncols; c++) {
        if (c != gc && ((b[c + 1] & 1) || (b[c + 1] & 6) == 6) && col_indexed(t, c)) return false;
    }
    return true;
}

/* SQLite sorts the rows into groups, so groups come out in ascending
 * GROUP BY order (NULLs first) when nothing else orders them; keys are
 * distinct, so an unstable sort is enough. With one GROUP BY term, a
 * sorter, and ORDER BY one DESC term, SQLite's groups come in descending
 * order (seen with 3.53: ties of `GROUP BY k ORDER BY count(*) DESC` come
 * last k first), so they are reversed then. */
static int group_cmp(const void *a, const void *b, void *arg) {
    int n = *(const int *)arg;
    const Value *x = ((const Group *)a)->key, *y = ((const Group *)b)->key;
    for (int i = 0; i < n; i++) {
        bool xn = x[i].type == VT_NULL, yn = y[i].type == VT_NULL;
        if (xn || yn) {
            if (xn != yn) return xn ? -1 : 1;
            continue;
        }
        int c = value_compare(x[i], y[i]);
        if (c) return c;
    }
    return 0;
}

static bool select_grouped(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                           ExprList *wins, int64_t limit, int64_t offset, RowSink *sink) {
    Arena *a = ctx->arena;
    DbError *err = ctx->err;
    ExprList calls = {0};
    for (int i = 0; i < ncols; i++) collect_aggs(rcs[i].e, &calls);
    collect_aggs(s->having, &calls);
    for (int i = 0; i < s->norder; i++) {
        if (ref[i] < 0) collect_aggs(s->order[i].e, &calls);
    }
    BindScope scope = {sl, rcs, ncols, ctx->parent, s};
    for (int i = 0; i < s->ngroup; i++) {
        int64_t num;
        if (term_number(s->group[i], &num)) { /* GROUP BY 2: the second result column, as SQLite */
            if (num < 1 || num > ncols) {
                vec_free(&calls);
                return db_error(err, "syntax_error", s->group[i]->off,
                                "%d%s GROUP BY term out of range - should be between 1 and %d", i + 1, nth(i), ncols);
            }
            *s->group[i] = *rcs[num - 1].e; /* the bound result expression (as an alias) */
        } else if (!bind_scoped(s->group[i], &scope, err)) {
            vec_free(&calls);
            return false;
        }
        if (has_aggregate(s->group[i])) {
            vec_free(&calls);
            db_error(err, "misuse_of_aggregate", s->group[i]->off,
                     "aggregate functions are not allowed in the GROUP BY clause");
            db_error_hint(err, "aggregates are allowed in the SELECT list, HAVING and ORDER BY");
            return false;
        }
    }
    if (!bind_scoped(s->having, &scope, err)) {
        vec_free(&calls);
        return false;
    }
    int nagg = (int)calls.len;
    AggKind *kinds = arena_alloc(a, sizeof(AggKind) * (size_t)(nagg + 1));
    for (int i = 0; i < nagg; i++) kinds[i] = aggregate_kind(calls.items[i]);

    int bare_agg = -1;
    for (int i = 0; i < nagg; i++) {
        if (kinds[i] == AGG_MIN || kinds[i] == AGG_MAX) bare_agg = i;
    }
    VEC(Group) groups = {0};
    HashMap index;
    hm_init(&index, false);
    StrBuf key;
    sb_init(&key);
    /* one group term with an integer value (or an integral real, as
     * distinct_key folds it): an open-addressing map of the number
     * instead of a byte key */
    size_t icap = 0, iused = 0;
    int64_t *ikeys = NULL;
    uint32_t *igrp = NULL; /* group + 1, 0 = empty */
    Value *gvals = arena_alloc(a, sizeof(Value) * (size_t)(s->ngroup + 1));
    bool ok = true;
    bool wide = sl->n > 1;
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    scan_narrow(&sc, s->where);
    scan_covering(&sc, s);
    if (!wins->len) { /* aggregates of a whole slice from column copies */
        AggState *states = arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1));
        size_t rowpos;
        bool any;
        if (agg_scan_copies(&sc, s, calls.items, kinds, nagg, bare_agg, states, &rowpos, &any, &ok) && ok && any) {
            const Row *r = sl->src[0].t->rows.items[rowpos];
            Group ng = {.row = r->vals, .rowid = r->rowid, .states = states};
            ng.key = arena_alloc_raw(a, sizeof(Value));
            vec_push(&groups, ng);
        }
        GroupOut *go;
        size_t ngo;
        if (s->ngroup >= 1 && ok && !sc.done && group_scan_copies(&sc, s, calls.items, kinds, nagg, bare_agg, a, &go, &ngo, &ok)) {
            const Table *t = sl->src[0].t;
            for (size_t g = 0; g < ngo; g++) {
                const Row *r = t->rows.items[go[g].rowpos];
                Group ng = {.row = r->vals, .rowid = r->rowid, .states = go[g].states};
                ng.key = arena_alloc_raw(a, sizeof(Value) * 2);
                ng.key[0] = go[g].key;
                ng.key[1] = go[g].key2;
                vec_push(&groups, ng);
            }
            free(go);
        }
    }
    while (ok && scan_next(&sc, &ok)) {
        bool keep = true;
        if (!sc.exact) ok = where_ok(ctx, s->where, &keep);
        if (!ok || !keep) continue;
        for (int i = 0; i < s->ngroup && ok; i++) ok = eval_expr(ctx, s->group[i], &gvals[i]);
        if (!ok) break;
        void *slot = NULL;
        size_t g = 0, islot = 0;
        bool fresh = false, found = false, as_int = false;
        int64_t iv = 0;
        if (s->ngroup == 1) {
            Value v = gvals[0];
            if (v.type == VT_INT) as_int = true, iv = v.u.i;
            else if (v.type == VT_REAL && v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0 &&
                     (double)(int64_t)v.u.r == v.u.r) {
                as_int = true, iv = (int64_t)v.u.r;
            }
        }
        if (as_int) {
            if (iused * 2 >= icap) { /* grow (load ≤ 1/2) */
                size_t ncap = icap ? icap * 2 : 64;
                int64_t *nk = xmalloc(sizeof(int64_t) * ncap);
                uint32_t *ng = xcalloc(ncap, sizeof(uint32_t));
                for (size_t i = 0; i < icap; i++) {
                    if (!igrp[i]) continue;
                    size_t j = (size_t)(((uint64_t)ikeys[i] * 0x9E3779B97F4A7C15ull) >> 32) & (ncap - 1);
                    while (ng[j]) j = (j + 1) & (ncap - 1);
                    nk[j] = ikeys[i];
                    ng[j] = igrp[i];
                }
                free(ikeys);
                free(igrp);
                ikeys = nk;
                igrp = ng;
                icap = ncap;
            }
            islot = (size_t)(((uint64_t)iv * 0x9E3779B97F4A7C15ull) >> 32) & (icap - 1);
            while (igrp[islot] && ikeys[islot] != iv) islot = (islot + 1) & (icap - 1);
            if (igrp[islot]) found = true, g = igrp[islot] - 1;
        } else if (s->ngroup == 0) { /* one group: no key */
            if (groups.len) found = true, g = 0;
        } else {
            distinct_key(&key, gvals, s->ngroup);
            if (hm_get(&index, key.buf, key.len, &slot)) found = true, g = (size_t)(uintptr_t)slot - 1;
        }
        if (!found) {
            fresh = true;
            Group ng = {0};
            ng.states = arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1));
            if (wide) ng.buf = arena_alloc_raw(a, sizeof(Value) * (size_t)(sl->width + 1));
            ng.key = arena_alloc_raw(a, sizeof(Value) * (size_t)(s->ngroup + 1));
            memcpy(ng.key, gvals, sizeof(Value) * (size_t)s->ngroup);
            vec_push(&groups, ng);
            g = groups.len - 1;
            if (as_int) {
                ikeys[islot] = iv;
                igrp[islot] = (uint32_t)(g + 1);
                iused++;
            } else if (s->ngroup) {
                hm_put(&index, key.buf, key.len, (void *)(uintptr_t)(g + 1));
            }
        }
        AggState *gst = groups.items[g].states;
        for (int i = 0; i < nagg; i++) {
            if (!agg_step(&gst[i], kinds[i], calls.items[i], ctx)) {
                ok = false;
                break;
            }
        }
        /* Bare columns as in SQLite: the group's first row, or with min()/
         * max() the row where the last of them last took a new value. */
        if (fresh || (bare_agg >= 0 && groups.items[g].states[bare_agg].hit)) {
            if (wide) {
                memcpy(groups.items[g].buf, ctx->row, sizeof(Value) * (size_t)sl->width);
                groups.items[g].row = groups.items[g].buf;
            } else {
                groups.items[g].row = ctx->row;
            }
            groups.items[g].rowid = ctx->rowid;
        }
    }
    sb_free(&key);
    hm_free(&index);
    free(ikeys);
    free(igrp);
    if (s->ngroup) plan_note(ctx->db, "USE HASH TABLE FOR GROUP BY, GROUPS SORTED BY KEY");
    if (ok && s->ngroup && groups.len > 1) {
        qsort_r(groups.items, groups.len, sizeof *groups.items, group_cmp, &s->ngroup);
        if (s->ngroup == 1 && s->norder == 1 && s->order[0].desc && !group_by_index(s, sl, a)) {
            for (size_t i = 0, j = groups.len - 1; i < j; i++, j--) {
                Group tmp = groups.items[i];
                groups.items[i] = groups.items[j];
                groups.items[j] = tmp;
            }
        }
    }
    if (ok && s->ngroup == 0 && groups.len == 0 && !((Db *)ctx->db)->dry) {
        Group ng = {0};
        ng.states = arena_alloc(a, sizeof(AggState) * (size_t)(nagg + 1));
        int width = sl->n == 1 ? sl->src[0].t->ncols : sl->width;
        if (sl->n) ng.row = arena_alloc(a, sizeof(Value) * (size_t)(width + 1)); /* all NULL */
        vec_push(&groups, ng);
    }
    Collector c;
    collector_init(&c, s, rcs, ncols, ref, ctx, limit, offset);
    WinRows wrows = {0};
    Value *agg_vals = arena_alloc(a, sizeof(Value) * (size_t)(nagg + 1));
    for (size_t g = 0; g < groups.len && ok; g++) {
        Group *gr = &groups.items[g];
        for (int i = 0; i < nagg && ok; i++) ok = agg_final(&gr->states[i], kinds[i], calls.items[i], ctx, &agg_vals[i]);
        if (!ok) break;
        ctx->row = gr->row;
        ctx->rowid = gr->rowid;
        ctx->agg_vals = agg_vals;
        bool keep;
        ok = where_ok(ctx, s->having, &keep);
        if (ok && keep && wins->len) {
            Value *copy = arena_alloc_raw(a, sizeof(Value) * (size_t)(nagg + 1));
            memcpy(copy, agg_vals, sizeof(Value) * (size_t)nagg);
            vec_push(&wrows, ((WinRow){gr->row, gr->rowid, copy}));
        } else if (ok && keep) {
            ok = collect_row(&c);
        }
        ctx->agg_vals = NULL;
    }
    if (ok && wins->len) ok = window_finish(s, rcs, ncols, ref, ctx, wins, wrows.items, wrows.len, limit, offset, sink);
    else if (ok) ok = collector_finish(&c, limit, offset, sink);
    collector_free(&c);
    vec_free(&wrows);
    for (size_t g = 0; g < groups.len; g++) {
        for (int i = 0; i < nagg; i++) agg_free(&groups.items[g].states[i]);
    }
    vec_free(&groups);
    vec_free(&calls);
    return ok;
}

/* LIMIT / OFFSET: an integer, a real without a fraction or text that
 * reads as one; anything else (NULL, 1.5, 'abc') is SQLite's "datatype
 * mismatch". */
bool eval_limit(EvalCtx *ctx, Expr *e, int64_t *out) {
    Value v;
    if (!bind_expr(e, NULL, ctx->err) || !eval_expr(ctx, e, &v)) return false;
    if (v.type == VT_TEXT) {
        bool whole;
        Value n = text_to_number(v.u.s, v.n, &whole);
        if (whole) v = n;
    }
    if (v.type == VT_REAL && v.u.r == floor(v.u.r) && v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0) {
        v = v_int((int64_t)v.u.r);
    }
    if (v.type != VT_INT) {
        db_error(ctx->err, "syntax_error", ERR_AT_STATEMENT, "datatype mismatch"); /* found while running */
        db_error_hint(ctx->err, "expected an integer for LIMIT or OFFSET, found %s",
                      v.type == VT_NULL ? "NULL" : v.type == VT_REAL ? "a real" : v.type == VT_TEXT ? "text" : "a blob");
        return false;
    }
    *out = v.u.i;
    return true;
}

static bool select_on(Db *db, Select *s, const SourceList *sl, RowSink *sink, EvalCtx *ctxp);

/* ---- subqueries ---- */

/* Collects first-column values; stops (false without an error) at max. */
typedef struct ListSink {
    VEC(Value) vals;
    size_t max;
    bool one_col;
    uint32_t off;
} ListSink;

static bool list_begin(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    ListSink *ls = k->ud;
    if (ls->one_col && ncols != 1) {
        return db_error(k->err, "syntax_error", ls->off, "sub-select returns %d columns - expected 1", ncols);
    }
    return true;
}

static bool list_row(RowSink *k, const Value *vals) {
    ListSink *ls = k->ud;
    vec_push(&ls->vals, vals[0]);
    return ls->max == 0 || ls->vals.len < ls->max;
}

/* SubqueryFn for eval: runs e->sub with ctx as the enclosing query.
 * Uncorrelated results are computed once per statement. */
static bool subquery_hook(EvalCtx *ctx, const Expr *e, size_t max, const Value **vals, size_t *n) {
    Select *sub = e->sub;
    if (sub->cached) {
        *vals = sub->cache;
        *n = sub->ncache;
        return true;
    }
    ListSink ls = {.max = max, .one_col = e->kind != EX_EXISTS, .off = e->off};
    RowSink sink = {list_begin, list_row, &ls, ctx->err, NULL};
    bool ok = run_select(ctx->db, sub, &sink, ctx->err, ctx);
    if (!ok && ctx->err->set) {
        vec_free(&ls.vals);
        return false;
    }
    Value *copy = arena_alloc_raw(ctx->arena, sizeof(Value) * (ls.vals.len + 1));
    if (ls.vals.len) memcpy(copy, ls.vals.items, sizeof(Value) * ls.vals.len);
    *vals = copy;
    *n = ls.vals.len;
    vec_free(&ls.vals);
    if (!sub->correlated && !((Db *)ctx->db)->dry) {
        sub->cached = true;
        sub->cache = copy;
        sub->ncache = *n;
    }
    return true;
}

void eval_ctx_for(EvalCtx *ctx, Db *db, const SourceList *sl, DbError *err) {
    memset(ctx, 0, sizeof *ctx);
    ctx->arena = &db->stmt_arena;
    ctx->err = err;
    ctx->subquery = subquery_hook;
    ctx->db = db;
    ctx->scope = sl;
}

/* VALUES (…), …: columns column1, column2, … */
static bool run_values(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    Arena *a = &db->stmt_arena;
    EvalCtx ctx = {.arena = a, .err = err, .subquery = subquery_hook, .db = db, .parent = outer, .sel = s};
    int n = s->values_len;
    const char **names = arena_alloc(a, sizeof(char *) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        char buf[32];
        snprintf(buf, sizeof buf, "column%d", i + 1);
        names[i] = arena_strndup(a, buf, strlen(buf));
    }
    int *affs = arena_alloc(a, sizeof(int) * (size_t)(n + 1));
    for (int i = 0; i < n; i++) affs[i] = -1; /* SQLite: VALUES columns have none */
    sink->aff = affs;
    bool begun = sink->begin(sink, n, names);
    sink->aff = NULL;
    if (!begun) return false;
    Value *row = arena_alloc(a, sizeof(Value) * (size_t)(n + 1));
    BindScope sc = {NULL, NULL, 0, outer, s};
    bool more = !db->dry; /* a dry run only binds */
    for (int r = 0; r < s->nvalues; r++) {
        for (int i = 0; i < n; i++) {
            if (!bind_scoped(s->values[r][i], &sc, err)) return false;
            if (more && !eval_expr(&ctx, s->values[r][i], &row[i])) return false;
        }
        if (more) more = sink->row(sink, row); /* false: the sink stopped */
    }
    for (int r = 0; r < s->nvalues; r++) {
        for (int i = 0; i < n; i++) {
            if (!check_unrun(&ctx, s->values[r][i])) return false;
        }
    }
    return db->dry || more;
}

static bool run_query(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer);

/* Queries running inside each other (subqueries, CTEs materialized for
 * other CTEs): each level is several large executor frames, so a chain
 * of thousands of CTEs each reading the one before would overflow the
 * stack. */
enum { RUN_MAX_DEPTH = 400 };
static int run_depth;

static bool run_select_in(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    s->ran = true;
    if (!s->nctes) return run_query(db, s, sink, err, outer);
    size_t depth = db->ctes.len;
    for (int i = 0; i < s->nctes; i++) vec_push(&db->ctes, &s->ctes[i]);
    bool ok = run_query(db, s, sink, err, outer);
    db->ctes.len = depth;
    return ok;
}

bool run_select(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    if (run_depth >= RUN_MAX_DEPTH) {
        db_error(err, "too_complex", ERR_AT_STATEMENT, "queries nested too deeply (CTEs reading CTEs, subqueries)");
        db_error_hint(err, "the limit is %d queries running inside each other; split the query", RUN_MAX_DEPTH);
        return false;
    }
    run_depth++;
    bool ok = run_select_in(db, s, sink, err, outer);
    run_depth--;
    return ok;
}

static bool run_query(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    if (s->compound) return run_compound(db, s, sink, err, outer);
    if (s->values) return run_values(db, s, sink, err, outer);
    EvalCtx ctx = {.arena = &db->stmt_arena, .err = err, .subquery = subquery_hook, .db = db,
                   .parent = outer, .sel = s};
    SourceList sl;
    if (!build_sources(db, s, &sl, &ctx)) return false;
    ctx.scope = &sl;
    return select_on(db, s, &sl, sink, &ctx);
}

/* Appends one result column per column of source k (* or t.*). */
static void expand_source(Arena *a, const SourceList *sl, int k, bool all, uint32_t off, void *vcols) {
    VEC(ResultCol) *cols = vcols;
    const Source *src = &sl->src[k];
    for (int c = 0; c < src->t->ncols; c++) {
        if (!all && src->hidden && src->hidden[c]) continue;
        ResultCol x = {0};
        x.e = arena_alloc(a, sizeof(Expr));
        x.e->kind = EX_COLUMN;
        x.e->off = off;
        x.e->name = src->t->cols[c].name;
        x.e->table = src->name;
        x.text = src->t->cols[c].name;
        vec_push(cols, x);
    }
}

static bool out_sink_begin(RowSink *k, int ncols, const char *const *names) {
    out_begin_rows(k->ud, ncols, names);
    return true;
}

/* A statement's output is one line built in memory before it is written
 * (an error replaces it), so its size is capped: past this a query fails
 * instead of the process running out of memory (fuzzer: a 100 KB text
 * selected over a 300 x 300 join, 9 GB). */
enum { OUTPUT_MAX_BYTES = 512 << 20 };

static bool out_sink_row(RowSink *k, const Value *vals) {
    Output *o = k->ud;
    out_row(o, vals);
    if (o->line.len <= OUTPUT_MAX_BYTES) return true;
    db_error(k->err, "too_complex", ERR_AT_STATEMENT, "the result is larger than %d MB", OUTPUT_MAX_BYTES >> 20);
    db_error_hint(k->err, "results are limited to %d MB of output per statement; add a LIMIT or select fewer columns",
                  OUTPUT_MAX_BYTES >> 20);
    return false;
}

bool exec_select(Db *db, Select *s, Output *out, DbError *err) {
    RowSink sink = {out_sink_begin, out_sink_row, out, err, NULL};
    if (!run_select(db, s, &sink, err, NULL)) return false;
    out_end_rows(out);
    return true;
}

/* ---- subqueries that never ran ---- */

static bool is_false_literal(const Expr *e) {
    return e && e->kind == EX_LITERAL && e->lit.type == VT_INT && e->lit.u.i == 0;
}

/* SQLite binds every subquery when the statement is prepared, so an
 * unknown name in one is an error even if no row ever needs its value.
 * Here subqueries bind when they first run; the ones that did not run are
 * run dry afterwards (Db.dry: no rows, nothing cached) to bind them. */
bool check_unrun(EvalCtx *ctx, Expr *e) {
    if (!e) return true;
    /* SQLite's parser folds `x AND 0` (integer 0 or FALSE) to 0 before
     * binding, so names below it are never checked */
    if (e->kind == EX_BINARY && e->op == OP_AND && (is_false_literal(e->a) || is_false_literal(e->b))) return true;
    if (e->sub && !e->sub->ran) {
        Db *db = ctx->db;
        ListSink ls = {.max = 1, .one_col = e->kind != EX_EXISTS, .off = e->off};
        RowSink sink = {list_begin, list_row, &ls, ctx->err, NULL};
        db->dry++;
        bool ok = run_select(db, e->sub, &sink, ctx->err, ctx);
        db->dry--;
        vec_free(&ls.vals);
        if (!ok && ctx->err->set) return false;
    }
    if (!check_unrun(ctx, e->a) || !check_unrun(ctx, e->b) || !check_unrun(ctx, e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!check_unrun(ctx, e->args[i])) return false;
    }
    for (int i = 0; i < e->nagg_order; i++) {
        if (!check_unrun(ctx, e->agg_order[i].e)) return false;
    }
    if (e->win) {
        for (int i = 0; i < e->win->npart; i++) {
            if (!check_unrun(ctx, e->win->part[i])) return false;
        }
        for (int i = 0; i < e->win->norder; i++) {
            if (!check_unrun(ctx, e->win->order[i].e)) return false;
        }
    }
    return true;
}

/* check_unrun over every expression of one query (ctx: its context). */
static bool check_unrun_select(EvalCtx *ctx, Select *s) {
    for (int i = 0; i < s->ncols; i++) {
        if (s->cols[i].e->kind != EX_STAR && !check_unrun(ctx, s->cols[i].e)) return false;
    }
    if (!check_unrun(ctx, s->where) || !check_unrun(ctx, s->having)) return false;
    for (int i = 0; i < s->ngroup; i++) {
        if (!check_unrun(ctx, s->group[i])) return false;
    }
    for (int i = 0; i < s->norder; i++) {
        if (!check_unrun(ctx, s->order[i].e)) return false;
    }
    for (int i = 0; i < s->nfrom; i++) {
        if (!check_unrun(ctx, s->from[i].on)) return false;
    }
    return true;
}

static bool select_on_rows(Db *db, Select *s, const SourceList *sl, RowSink *sink, EvalCtx *ctxp);

static bool select_on(Db *db, Select *s, const SourceList *sl, RowSink *sink, EvalCtx *ctxp) {
    bool ok = select_on_rows(db, s, sl, sink, ctxp);
    if (!ok && ctxp->err->set) return false;
    /* also when the sink stopped early (false without an error) */
    return check_unrun_select(ctxp, s) && ok;
}

static bool select_on_rows(Db *db, Select *s, const SourceList *sl, RowSink *sink, EvalCtx *ctxp) {
    Arena *a = &db->stmt_arena;
    EvalCtx ctx = *ctxp; /* subqueries run below point at this copy */
    DbError *err = ctx.err;
    BindScope base = {sl, NULL, 0, ctx.parent, s};
    /* expand * into one expression per column */
    VEC(ResultCol) cols = {0};
    for (int i = 0; i < s->ncols; i++) {
        ResultCol rc = s->cols[i];
        if (rc.e->kind != EX_STAR) {
            vec_push(&cols, rc);
            continue;
        }
        if (sl->n == 0) {
            vec_free(&cols);
            return db_error(err, "syntax_error", rc.e->off, "no tables specified");
        }
        bool found = false;
        for (int k = 0; k < sl->n; k++) {
            const char *q = rc.e->table;
            if (q && ascii_casecmp_n(q, strlen(q), sl->src[k].name, strlen(sl->src[k].name))) continue;
            expand_source(a, sl, k, q != NULL, rc.e->off, &cols);
            found = true;
        }
        if (!found) {
            vec_free(&cols);
            return db_error(err, "no_such_table", rc.e->off, "no such table: %s", rc.e->table);
        }
    }
    int ncols = (int)cols.len;
    ResultCol *rcs = arena_alloc(a, sizeof(ResultCol) * (cols.len + 1));
    if (cols.len) memcpy(rcs, cols.items, sizeof(ResultCol) * cols.len);
    vec_free(&cols);

    for (int i = 0; i < ncols; i++) {
        if (!bind_scoped(rcs[i].e, &base, err)) return false;
    }
    BindScope where_scope = {sl, rcs, ncols, ctx.parent, s};
    if (!bind_scoped(s->where, &where_scope, err) || !agg_check_where(s->where, err)) return false;
    int64_t limit = -1, offset = 0;
    if (s->limit && !eval_limit(&ctx, s->limit, &limit)) return false;
    if (s->offset && !eval_limit(&ctx, s->offset, &offset)) return false;
    if (offset < 0) offset = 0;

    const char **names = arena_alloc(a, sizeof(char *) * (size_t)(ncols + 1));
    Value *row = arena_alloc(a, sizeof(Value) * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) names[i] = result_name(&rcs[i]);
    int *affs = arena_alloc(a, sizeof(int) * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) {
        const Expr *e = rcs[i].e;
        affs[i] = e->kind == EX_COLUMN ? e->aff : e->kind == EX_CAST ? e->cast_aff : -1;
    }
    s->res0 = ncols > 0 ? rcs[0].e : NULL;
    sink->aff = affs;
    bool begun = sink->begin(sink, ncols, names);
    sink->aff = NULL;
    if (!begun) return false;

    /* as SQLite: GROUP BY, HAVING or an aggregate in the result makes the
     * query aggregate; an aggregate in ORDER BY alone is a misuse */
    bool grouped = s->ngroup > 0 || s->having;
    for (int i = 0; i < ncols && !grouped; i++) grouped = has_aggregate(rcs[i].e);
    for (int i = 0; i < s->norder && !grouped; i++) {
        const Expr *ag = agg_find(s->order[i].e);
        if (ag) {
            db_error(err, "misuse_of_aggregate", ag->off, "misuse of aggregate: %s()", ag->name);
            db_error_hint(err, "an aggregate in ORDER BY needs an aggregate query: GROUP BY, or an aggregate in the "
                               "SELECT list");
            return false;
        }
    }
    ExprList wins = {0};
    for (int i = 0; i < ncols; i++) collect_windows(rcs[i].e, &wins);
    for (int i = 0; i < s->norder; i++) collect_windows(s->order[i].e, &wins);
    if (wins.len) {
        int *ref = arena_alloc(a, sizeof(int) * (size_t)(s->norder + 1));
        bool ok = resolve_order(s, &base, rcs, ncols, ref, err);
        if (ok && grouped) ok = select_grouped(s, sl, rcs, ncols, ref, &ctx, &wins, limit, offset, sink);
        else if (ok) ok = select_windowed(s, sl, rcs, ncols, ref, &ctx, &wins, limit, offset, sink);
        vec_free(&wins);
        return ok;
    }
    if (grouped || s->norder || s->distinct) {
        int *ref = arena_alloc(a, sizeof(int) * (size_t)(s->norder + 1));
        if (!resolve_order(s, &base, rcs, ncols, ref, err)) return false;
        if (grouped) return select_grouped(s, sl, rcs, ncols, ref, &ctx, &wins, limit, offset, sink);
        return select_buffered(s, sl, rcs, ncols, ref, &ctx, limit, offset, sink);
    }
    int64_t produced = 0;
    Scan sc;
    scan_init(&sc, sl, s->from, &ctx);
    scan_narrow(&sc, s->where);
    scan_covering(&sc, s);
    bool ok = true;
    EmbedRows er;
    er_init(&er, s, sl, rcs, ncols, false, &ctx);
    EmitRow em = {&ctx, rcs, ncols, row, sink};
    while (limit != 0 && scan_next(&sc, &ok)) {
        if (s->where && !sc.exact) {
            Value w;
            if (!eval_expr(&ctx, s->where, &w)) return false;
            if (value_truth(w) != 1) continue;
        }
        if (offset > 0) {
            offset--;
            continue;
        }
        produced++;
        if (er.on) {
            er_push(&er, &ctx);
            if (er.n == EMBED_ROWS && !er_flush(&er, s, rcs, ncols, false, &ctx, emit_one, &em)) return false;
        } else if (!emit_one(&em)) {
            return false;
        }
        if (limit > 0 && produced >= limit) break;
    }
    if (ok && !er_flush(&er, s, rcs, ncols, false, &ctx, emit_one, &em)) return false;
    return ok;
}
