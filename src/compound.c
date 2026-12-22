/* Compound SELECTs: UNION [ALL], INTERSECT, EXCEPT (left-associative),
 * with ORDER BY / LIMIT on the combined rows. See exec_int.h. */
#include "exec_int.h"

#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* Result rows of one core, copied into the statement arena. */
typedef struct RowBuf {
    Arena *a;
    int ncols;                /* -1 until the first core starts */
    const char *const *names; /* from the first core */
    const char *op;           /* for the column count error */
    uint32_t off;
    VEC(Value *) rows;
    int *aff;                 /* the compound's column affinities so far (-1 none) */
} RowBuf;

static bool num_aff(int a) { return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL; }

static bool buf_begin(RowSink *k, int ncols, const char *const *names) {
    RowBuf *b = k->ud;
    if (b->ncols >= 0 && ncols != b->ncols) {
        return db_error(k->err, "syntax_error", b->off,
                        "SELECTs to the left and right of %s do not have the same number of result columns",
                        b->op);
    }
    b->ncols = ncols;
    if (!b->names) b->names = names;
    /* SQLite: a compound's column has the affinity all its cores share
     * (numeric ones of different kinds: NUMERIC), else none */
    if (!b->aff) {
        b->aff = arena_alloc(b->a, sizeof(int) * (size_t)(ncols + 1));
        for (int i = 0; i < ncols; i++) b->aff[i] = k->aff ? k->aff[i] : -1;
    } else {
        for (int i = 0; i < ncols; i++) {
            int x = b->aff[i], y = k->aff ? k->aff[i] : -1;
            b->aff[i] = x == y ? x : num_aff(x) && num_aff(y) ? AFF_NUMERIC : -1;
        }
    }
    return true;
}

static bool buf_row(RowSink *k, const Value *vals) {
    RowBuf *b = k->ud;
    Value *copy = arena_alloc_raw(b->a, sizeof(Value) * (size_t)(b->ncols + 1));
    memcpy(copy, vals, sizeof(Value) * (size_t)b->ncols);
    vec_push(&b->rows, copy);
    return true;
}

static const char *op_name(CompoundOp op) {
    switch (op) {
    case CO_UNION: return "UNION";
    case CO_UNION_ALL: return "UNION ALL";
    case CO_INTERSECT: return "INTERSECT";
    case CO_EXCEPT: return "EXCEPT";
    }
    return "UNION";
}

static _Thread_local int sort_ncols; /* for cmp_rows (qsort has no context) */
static _Thread_local const int *sort_colls;

static int cmp_rows(const void *x, const void *y) {
    const Value *a = *(Value *const *)x, *b = *(Value *const *)y;
    for (int i = 0; i < sort_ncols; i++) {
        int c = sort_colls[i] ? value_compare_coll(a[i], b[i], sort_colls[i]) : value_compare(a[i], b[i]);
        if (c) return c;
    }
    return 0;
}

/* The key of a row for UNION/INTERSECT/EXCEPT: texts as their columns'
 * collations see them (NOCASE: 'A' = 'a'). */
static void row_key(StrBuf *key, Arena *a, const Value *r, int ncols, const int *colls, bool any) {
    if (!any) {
        distinct_key(key, r, ncols);
        return;
    }
    Value tmp[64], *k = ncols <= 64 ? tmp : arena_alloc_raw(a, sizeof(Value) * (size_t)ncols);
    for (int i = 0; i < ncols; i++) k[i] = value_coll_key(a, r[i], colls[i]);
    distinct_key(key, k, ncols);
}

/* acc = acc op rb. UNION, INTERSECT and EXCEPT give distinct rows, in
 * ascending order of all columns as SQLite's (it collects them in an
 * index); UNION ALL appends. */
static void combine(RowBuf *acc, RowBuf *rb, CompoundOp op, const int *colls) {
    if (op == CO_UNION_ALL) {
        for (size_t i = 0; i < rb->rows.len; i++) vec_push(&acc->rows, rb->rows.items[i]);
        return;
    }
    bool any = false;
    for (int i = 0; i < acc->ncols; i++) any = any || colls[i];
    StrBuf key;
    sb_init(&key);
    HashMap right, seen;
    hm_init(&right, false);
    hm_init(&seen, false);
    if (op != CO_UNION) {
        for (size_t i = 0; i < rb->rows.len; i++) {
            row_key(&key, acc->a, rb->rows.items[i], acc->ncols, colls, any);
            hm_put(&right, key.buf, key.len, NULL);
        }
    }
    /* Equal rows (1 and 1.0), as SQLite keeps them: within one input the
     * first; a row of UNION's right input replaces an equal one of the
     * left (each input deduplicated first). */
    size_t out = 0;
    for (size_t i = 0; i < acc->rows.len; i++) {
        Value *r = acc->rows.items[i];
        row_key(&key, acc->a, r, acc->ncols, colls, any);
        if (hm_get(&seen, key.buf, key.len, NULL)) continue;
        if (op == CO_INTERSECT && !hm_get(&right, key.buf, key.len, NULL)) continue;
        if (op == CO_EXCEPT && hm_get(&right, key.buf, key.len, NULL)) continue;
        hm_put(&seen, key.buf, key.len, (void *)(uintptr_t)(out + 1));
        acc->rows.items[out++] = r;
    }
    acc->rows.len = out;
    if (op == CO_UNION) {
        HashMap taken; /* keys already given by the right input */
        hm_init(&taken, false);
        for (size_t i = 0; i < rb->rows.len; i++) {
            Value *r = rb->rows.items[i];
            row_key(&key, acc->a, r, acc->ncols, colls, any);
            if (hm_get(&taken, key.buf, key.len, NULL)) continue;
            hm_put(&taken, key.buf, key.len, NULL);
            void *slot = NULL;
            if (hm_get(&seen, key.buf, key.len, &slot)) {
                acc->rows.items[(size_t)(uintptr_t)slot - 1] = r;
                continue;
            }
            vec_push(&acc->rows, r);
        }
        hm_free(&taken);
    }
    hm_free(&right);
    hm_free(&seen);
    sb_free(&key);
    sort_ncols = acc->ncols;
    sort_colls = colls;
    if (acc->rows.len > 1) qsort(acc->rows.items, acc->rows.len, sizeof *acc->rows.items, cmp_rows);
}

/* ORDER BY terms of a compound name result columns: a number, or a name
 * of the first core's result. */
static bool resolve_terms(const Select *w, const RowBuf *acc, int *ref, DbError *err) {
    for (int i = 0; i < w->norder; i++) {
        const Expr *e = w->order[i].e;
        if (e->kind == EX_COLLATE) e = e->a; /* (ORDER BY 1 COLLATE NOCASE) */
        ref[i] = -1;
        int64_t num;
        if (term_number(e, &num)) {
            if (num < 1 || num > acc->ncols) {
                return db_error(err, "syntax_error", e->off,
                                "%d%s ORDER BY term out of range - should be between 1 and %d", i + 1,
                                i == 0 ? "st" : i == 1 ? "nd" : i == 2 ? "rd" : "th", acc->ncols);
            }
            ref[i] = (int)num - 1;
        } else if (e->kind == EX_COLUMN) {
            for (int c = 0; c < acc->ncols && ref[i] < 0; c++) {
                const char *n = acc->names[c];
                if (ascii_casecmp_n(n, strlen(n), e->name, strlen(e->name)) == 0) ref[i] = c;
            }
        }
        if (ref[i] < 0) {
            return db_error(err, "syntax_error", e->off,
                            "%d%s ORDER BY term does not match any column in the result set", i + 1,
                            i == 0 ? "st" : i == 1 ? "nd" : i == 2 ? "rd" : "th");
        }
    }
    return true;
}

static bool finish(Db *db, Select *w, RowBuf *acc, const int *colls, RowSink *sink, DbError *err) {
    Arena *a = &db->stmt_arena;
    EvalCtx ctx = {.arena = a, .err = err};
    int64_t limit = -1, offset = 0;
    if (w->limit && !eval_limit(&ctx, w->limit, &limit)) return false;
    if (w->offset && !eval_limit(&ctx, w->offset, &offset)) return false;
    if (offset < 0) offset = 0;
    size_t n = acc->rows.len;
    SortRow *rows = arena_alloc_raw(a, sizeof(SortRow) * (n + 1));
    for (size_t i = 0; i < n; i++) rows[i].vals = acc->rows.items[i];
    if (w->norder) {
        int *ref = arena_alloc(a, sizeof(int) * (size_t)(w->norder + 1));
        if (!resolve_terms(w, acc, ref, err)) return false;
        for (size_t i = 0; i < n; i++) {
            rows[i].keys = arena_alloc_raw(a, sizeof(Value) * (size_t)(w->norder + 1));
            for (int t = 0; t < w->norder; t++) rows[i].keys[t] = rows[i].vals[ref[t]];
        }
        /* a term sorts by its result column's collation unless it has its own COLLATE */
        OrderTerm *terms = arena_alloc(a, sizeof(OrderTerm) * (size_t)(w->norder + 1));
        for (int t = 0; t < w->norder; t++) {
            terms[t] = w->order[t];
            if (terms[t].e && terms[t].e->kind != EX_COLLATE) {
                Expr *x = arena_alloc(a, sizeof(Expr));
                x->coll = colls[ref[t]];
                terms[t].e = x;
            }
        }
        sort_rows(rows, n, terms, w->norder);
    }
    sink->aff = acc->aff;
    bool begun = sink->begin(sink, acc->ncols, acc->names);
    sink->aff = NULL;
    if (!begun) return false;
    int64_t produced = 0;
    for (size_t i = (size_t)offset; i < n && limit != 0; i++) {
        if (!sink->row(sink, rows[i].vals)) return false;
        if (limit > 0 && ++produced >= limit) break;
    }
    return true;
}

bool run_compound(Db *db, Select *w, RowSink *sink, DbError *err, EvalCtx *outer) {
    Arena *a = &db->stmt_arena;
    RowBuf acc = {.a = a, .ncols = -1, .op = "UNION"};
    RowSink ask = {buf_begin, buf_row, &acc, err, NULL, NULL};
    Select *core = w->compound;
    bool ok = run_select(db, core, &ask, err, outer);
    w->correlated |= core->correlated;
    /* every core runs first: the columns' collations (for UNION, INTERSECT,
     * EXCEPT and the order) come from the leftmost core that has one */
    VEC(RowBuf) bufs = {0};
    for (Select *c = core; ok && c->next; c = c->next) {
        Select *right = c->next;
        RowBuf rb = {.a = a, .ncols = acc.ncols, .names = acc.names, .op = op_name(c->next_op), .aff = acc.aff};
        RowSink rsk = {buf_begin, buf_row, &rb, err, NULL, NULL};
        ok = run_select(db, right, &rsk, err, outer);
        w->correlated |= right->correlated;
        vec_push(&bufs, rb);
    }
    int *colls = arena_alloc(a, sizeof(int) * (size_t)(acc.ncols > 0 ? acc.ncols + 1 : 1));
    for (int i = 0; ok && i < acc.ncols; i++) {
        for (Select *c = core; c; c = c->next) {
            int k = c->res && i < c->nres ? expr_own_collation(c->res[i]) : -1;
            if (k >= 0) {
                colls[i] = k;
                break;
            }
        }
    }
    size_t b = 0;
    for (; core->next && b < bufs.len; core = core->next, b++) {
        if (ok) combine(&acc, &bufs.items[b], core->next_op, colls);
        vec_free(&bufs.items[b].rows);
    }
    vec_free(&bufs);
    /* SQLite: a compound subquery compares with its rightmost core's affinity */
    w->res0 = core->res0;
    w->res = core->res;
    w->nres = core->nres;
    if (ok) ok = finish(db, w, &acc, colls, sink, err);
    vec_free(&acc.rows);
    return ok;
}
