/* Result rows collected for DISTINCT, ORDER BY and LIMIT: see select_int.h. */
#include "select_int.h"

#include <string.h>

int compare_keys(const SortSpec *sp, const Value *a, const Value *b) {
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
        int coll = ot->e ? expr_collation(ot->e) : 0;
        c = coll ? value_compare_coll(a[i], b[i], coll) : value_compare(a[i], b[i]);
        if (c) return ot->desc ? -c : c;
    }
    return 0;
}

void sort_by_terms(KeySort by, const OrderTerm *terms, int nterms, KeyAt *a, size_t n) {
    bool some[16], *flag = nterms <= 8 ? some : xmalloc(sizeof *flag * 2 * (size_t)nterms);
    int few[8], *coll = nterms <= 8 ? few : xmalloc(sizeof *coll * (size_t)nterms);
    for (int i = 0; i < nterms; i++) {
        flag[i] = terms[i].desc;
        flag[nterms + i] = terms[i].nulls ? terms[i].nulls == 2 : terms[i].desc;
        coll[i] = terms[i].e ? expr_collation(terms[i].e) : 0;
    }
    by.n = nterms;
    by.desc = flag;
    by.nulls_last = flag + nterms;
    by.coll = coll;
    key_sort(&by, a, n, false);
    if (flag != some) free(flag);
    if (coll != few) free(coll);
}

static const Value *row_keys(const void *ud, uint32_t at) { return ((const SortRow *)ud)[at].keys; }

void sort_rows(SortRow *rows, size_t n, const OrderTerm *terms, int nterms) {
    if (n < 2) return;
    KeyAt *a = xmalloc(sizeof *a * n);
    for (size_t i = 0; i < n; i++) a[i].at = (uint32_t)i;
    sort_by_terms((KeySort){.vals = row_keys, .ud = rows}, terms, nterms, a, n);
    SortRow *was = xmalloc(sizeof *was * n);
    memcpy(was, rows, sizeof *was * n);
    for (size_t i = 0; i < n; i++) rows[i] = was[a[i].at];
    free(was);
    free(a);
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

enum { HEAP_MOST = 256, HEAP_FEW = 3, CUT_ROOM = 200 };

bool same_column(const Expr *a, const Expr *b) {
    return a->kind == EX_COLUMN && b->kind == EX_COLUMN && a->col == b->col && a->depth == b->depth && a->coll == b->coll;
}

bool order_in_result(const Select *s, const ResultCol *rcs, int ncols, const int *ref) {
    for (int i = 0; i < s->norder; i++) {
        const int own = ref[i] >= 0 ? expr_collation(rcs[ref[i]].e) : 0;
        bool shows = ref[i] >= 0 && (!own || own == expr_collation(s->order[i].e));
        for (int k = 0; k < ncols && !shows; k++) shows = same_column(s->order[i].e, rcs[k].e);
        if (!shows) return false;
    }
    return true;
}

static const Expr *key_expr(const Collector *c, int i) { return c->ref[i] >= 0 ? c->rcs[c->ref[i]].e : c->s->order[i].e; }

void collector_init(Collector *c, Select *s, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                    int64_t limit, int64_t offset) {
    memset(c, 0, sizeof *c);
    c->s = s;
    c->rcs = rcs;
    c->ncols = ncols;
    c->ref = ref;
    c->ctx = ctx;
    hm_init(&c->seen, false);
    sb_init(&c->key);
    if (s->norder && limit >= 0 && offset >= 0 && limit < 1000000 && offset < 1000000 &&
        (!s->distinct || order_in_result(s, rcs, ncols, ref))) {
        c->k = (size_t)(limit + offset);
        /* (a heap takes a row out for every better one: with rows that come in
         * the opposite order, cutting many down at once is twice as fast. But
         * it computes the columns of some rows more, which could fail) */
        bool plain = c->k > HEAP_FEW;
        for (int i = 0; i < ncols; i++) plain = plain && rcs[i].e->kind == EX_COLUMN;
        c->big = plain || c->k > HEAP_MOST;
        c->keys = arena_alloc(ctx->arena, sizeof(Value) * (size_t)(s->norder + 1));
        /* (a row worse by the first key: SQLite computes the others all the
         * same, and tells their errors) */
        c->first_tells = s->norder > 1;
        for (int i = 1; i < s->norder; i++) c->first_tells = c->first_tells && (key_expr(c, i)->kind == EX_COLUMN || key_expr(c, i)->kind == EX_FTS_AUX);
    }
}

void collector_free(Collector *c) {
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

/* The best k rows of all, sorted. */
static void cut_down(Collector *c) {
    sort_rows(c->rows.items, c->rows.len, c->s->order, c->s->norder);
    if (c->rows.len < c->k) return;
    c->rows.len = c->k;
    c->cut = c->rows.items[c->k - 1].keys;
}

static void heap_add(Collector *c, SortRow sr) {
    SortSpec sp = {c->s->order, c->s->norder};
    if (c->big) {
        if (c->cut && compare_keys(&sp, sr.keys, c->cut) >= 0) return;
        vec_push(&c->rows, sr);
        if (c->rows.len >= 2 * c->k + CUT_ROOM) cut_down(c);
        return;
    }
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

void collector_sorted(Collector *c) {
    c->sorted = true;
    c->big = false;
    c->k = 0;
}

void collector_keep(Collector *c, int width) {
    c->keep = 1 + width;
    if (!c->keys) c->keys = arena_alloc(c->ctx->arena, sizeof(Value) * (size_t)(c->s->norder + 1));
}

/* The current row as two values: its rowid and where its columns are. */
static Value *kept_values(Collector *c) {
    Arena *a = c->ctx->arena;
    const size_t width = (size_t)c->keep - 1;
    Value *v = arena_alloc_raw(a, sizeof *v * (2 + width));
    const Value *row = c->ctx->row;
    if (width && row) row = memcpy(v + 2, row, sizeof *v * width);
    v[0] = v_int(c->ctx->rowid);
    v[1] = v_blob((const char *)row, 0);
    return v;
}

/* The sort term that is result column i, or -1. */
static int term_of_col(const Collector *c, int i) {
    for (int k = 0; k < c->s->norder; k++) {
        if (c->ref[k] == i) return k;
    }
    return -1;
}

/* (with a LIMIT the keys first: a row that cannot be among the first needs no
 * more; as in SQLite, an error in its columns does not show) */
bool collect_row(Collector *c) {
    Arena *a = c->ctx->arena;
    SortRow sr;
    bool known = false; /* c->keys are this row's */
    if (c->sorted) {
        sr = (SortRow){.vals = c->keep ? kept_values(c) : arena_alloc_raw(a, sizeof(Value) * (size_t)(c->ncols + 1))};
        for (int i = 0; i < c->ncols; i++) {
            if (!eval_expr(c->ctx, c->rcs[i].e, &sr.vals[i])) return false;
        }
        vec_push(&c->rows, sr);
        return true;
    }
    if (c->keys && c->k && (c->big ? c->cut != NULL : c->rows.len == c->k)) {
        const SortSpec sp = {c->s->order, c->s->norder}, first = {c->s->order, 1};
        const Value *worst = c->big ? c->cut : c->rows.items[0].keys;
        c->last = c->keys;
        for (int i = 0; i < c->s->norder; i++) {
            if (!eval_expr(c->ctx, key_expr(c, i), &c->keys[i])) return false;
            if (!i && c->first_tells && compare_keys(&first, c->keys, worst) > 0) {
                c->seq++;
                return true;
            }
        }
        if (compare_keys(&sp, c->keys, worst) >= 0) {
            c->seq++;
            return true;
        }
        known = true;
    }
    sr.vals = c->keep ? kept_values(c) : arena_alloc_raw(a, sizeof(Value) * (size_t)(c->ncols + 1));
    for (int i = 0; i < c->ncols; i++) {
        const int k = known ? term_of_col(c, i) : -1;
        if (k >= 0) sr.vals[i] = c->keys[k];
        else if (!eval_expr(c->ctx, c->rcs[i].e, &sr.vals[i])) return false;
    }
    int64_t ik;
    /* DISTINCT under the result columns' collations: their keys */
    const Value *dv = sr.vals;
    if (c->s->distinct) {
        Value *kv = NULL;
        for (int i = 0; i < c->ncols; i++) {
            int coll = expr_collation(c->rcs[i].e);
            if (!coll || sr.vals[i].type != VT_TEXT) continue;
            if (!kv) {
                kv = arena_alloc_raw(a, sizeof(Value) * (size_t)(c->ncols + 1));
                memcpy(kv, sr.vals, sizeof(Value) * (size_t)c->ncols);
            }
            kv[i] = value_coll_key(a, sr.vals[i], coll);
        }
        if (kv) dv = kv;
    }
    if (c->s->distinct && c->ncols == 1 &&
        intset_key(dv[0].type == VT_INT, dv[0].u.i, dv[0].type == VT_REAL, dv[0].u.r, &ik)) {
        if (!intset_add(&c->iseen, ik)) return true; /* (one column: integers never meet the byte keys) */
    } else if (c->s->distinct && c->ncols == 1 && dv[0].type == VT_TEXT) {
        if (!bytesset_add(&c->tseen, dv[0].u.s, dv[0].n)) return true;
    } else if (c->s->distinct) {
        distinct_key(&c->key, dv, c->ncols);
        if (hm_get(&c->seen, c->key.buf, c->key.len, NULL)) return true;
        hm_put(&c->seen, c->key.buf, c->key.len, NULL);
    }
    sr.keys = arena_alloc_raw(a, sizeof(Value) * (size_t)(c->s->norder + 1));
    if (known) memcpy(sr.keys, c->keys, sizeof *sr.keys * (size_t)c->s->norder);
    for (int i = 0; i < c->s->norder && !known; i++) {
        if (c->ref[i] >= 0) sr.keys[i] = sr.vals[c->ref[i]];
        else if (!eval_expr(c->ctx, c->s->order[i].e, &sr.keys[i])) return false;
    }
    c->last = sr.keys;
    if (c->k) heap_add(c, sr);
    else vec_push(&c->rows, sr);
    return true;
}

const Value *collector_worst(const Collector *c) {
    return !c->k ? NULL : c->big ? c->cut : c->rows.len == c->k ? c->rows.items[0].keys : NULL;
}

bool collector_past(const Collector *c, int n) {
    const SortSpec sp = {c->s->order, n};
    if (!c->k || c->rows.len < c->k) return false;
    return compare_keys(&sp, c->last, c->rows.items[c->big ? c->k - 1 : 0].keys) > 0; /* (big: they came in that order) */
}

bool collector_finish(Collector *c, int64_t limit, int64_t offset, RowSink *sink) {
    if (c->big) cut_down(c);
    else if (c->k) heap_sort_out(c);
    else if (!c->sorted && c->s->norder && c->rows.len > 1) sort_rows(c->rows.items, c->rows.len, c->s->order, c->s->norder);
    int64_t produced = 0;
    for (size_t i = (size_t)offset; i < c->rows.len && limit != 0; i++) {
        if (!sink->row(sink, c->rows.items[i].vals)) return false;
        if (limit > 0 && ++produced >= limit) break;
    }
    return true;
}

bool where_ok(EvalCtx *ctx, Expr *where, bool *keep) {
    *keep = true;
    if (!where) return true;
    Value w;
    if (!eval_expr(ctx, where, &w)) return false;
    *keep = value_truth(w) == 1;
    return true;
}
