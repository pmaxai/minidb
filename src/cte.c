/* WITH RECURSIVE as SQLite runs it (lang_with.html, "Recursive Common
 * Table Expressions"): the initial select's rows go into a queue; one row
 * at a time leaves it (first in first out, or by the recursive select's
 * ORDER BY with ties first in), is added to the result (once OFFSET rows
 * were skipped; the recursion stops when LIMIT rows were added), and the
 * recursive select(s) run with that row alone as the table, their rows
 * queued (with UNION only rows never queued before).
 *
 * Ownership: rows in the queue are Row blocks (row_new) owned by the
 * queue until they move to the result table or are freed at the end;
 * tables live in db->temps (freed with the statement). */
#include <string.h>

#include "exec_int.h"

/* The CTE is materialized before the outer query reads it: a recursion
 * that only an outer LIMIT would end is stopped here. */
#define CTE_MAX_ROWS 1000000
#define CTE_MAX_QUEUE 4000000

typedef struct QRow {
    Row *r;
    uint64_t seq; /* arrival: ties of ORDER BY leave first in, first out */
} QRow;

typedef struct CteGen {
    Db *db;
    Cte *c;
    DbError *err;
    Table *result;
    int ncols;
    bool distinct;
    StrBuf key;
    HashMap seen;
    QRow *q;
    size_t qn, qhead, qcap; /* FIFO: q[qhead … qn); heap: q[0 … qn) */
    uint64_t seq;
    /* the recursive select's ORDER BY: result columns and directions */
    int norder;
    const OrderTerm *ot;
    int *ref;
    /* the loop's state (kept between calls when rows come on demand) */
    EvalCtx *parent;
    EvalCtx *reader;        /* the query that asks for the rows */
    Select *first_step;
    Table *work;
    int64_t limit, offset, added, skipped;
    bool done;
} Rec;

void ctes_push(Db *db, Cte *ctes, int n, const EvalCtx *outer) {
    for (int i = 0; i < n; i++) {
        Cte *c = &ctes[i];
        vec_push(&db->ctes, c);
        c->outer = outer;
        /* its rows were for another row of an enclosing query */
        if (c->table && cte_correlated(c)) c->table = NULL;
    }
    for (int i = 0; i < n; i++) ctes[i].scope = db->ctes.len; /* (each sees all of the list) */
}

CtesHidden ctes_hide(Db *db, size_t n) {
    CtesHidden h = {n, db->ctes.len - n, NULL};
    if (h.rest) {
        h.kept = arena_alloc(&db->stmt_arena, sizeof(Cte *) * h.rest);
        memcpy(h.kept, db->ctes.items + n, sizeof(Cte *) * h.rest);
    }
    db->ctes.len = n;
    return h;
}

void ctes_show(Db *db, CtesHidden h) {
    for (size_t i = 0; i < h.rest; i++) db->ctes.items[h.n + i] = h.kept[i];
    db->ctes.len = h.n + h.rest;
}

bool cte_correlated(const Cte *c) {
    if (c->sel->correlated) return true;
    for (const Select *s = c->sel->compound; s; s = s->next) { /* (a recursive one's selects run one by one) */
        if (s->correlated) return true;
    }
    return false;
}

void cte_reader_correlated(const Cte *c, const EvalCtx *reader) {
    for (const EvalCtx *m = reader; m && m != c->outer; m = m->parent) {
        if (m->sel) m->sel->correlated = m->sel->no_memo = true;
    }
}

static bool refs_cte(const Select *core, const char *name) {
    for (int i = 0; i < core->nfrom; i++) {
        const FromItem *it = &core->from[i];
        if (!it->sub && !it->is_func && it->name &&
            ascii_casecmp_n(it->name, strlen(it->name), name, strlen(name)) == 0) {
            return true;
        }
    }
    return false;
}

/* Queue order: the ORDER BY terms (NULL first ascending, last descending
 * unless NULLS says otherwise), then arrival. */
static int qcmp(const Rec *rc, const QRow *a, const QRow *b) {
    for (int i = 0; i < rc->norder; i++) {
        Value x = a->r->vals[rc->ref[i]], y = b->r->vals[rc->ref[i]];
        const OrderTerm *t = &rc->ot[i];
        int c;
        if ((x.type == VT_NULL || y.type == VT_NULL) && t->nulls) {
            if (x.type == VT_NULL && y.type == VT_NULL) continue;
            bool first = t->nulls == 1;
            c = x.type == VT_NULL ? (first ? -1 : 1) : (first ? 1 : -1);
            return c;
        }
        c = value_compare(x, y);
        if (t->desc) c = -c;
        if (c) return c;
    }
    return (a->seq > b->seq) - (a->seq < b->seq);
}

static void heap_up(Rec *rc, size_t i) {
    while (i > 0) {
        size_t p = (i - 1) / 2;
        if (qcmp(rc, &rc->q[i], &rc->q[p]) >= 0) break;
        QRow t = rc->q[i];
        rc->q[i] = rc->q[p];
        rc->q[p] = t;
        i = p;
    }
}

static void heap_down(Rec *rc, size_t i) {
    for (;;) {
        size_t l = 2 * i + 1, r = l + 1, m = i;
        if (l < rc->qn && qcmp(rc, &rc->q[l], &rc->q[m]) < 0) m = l;
        if (r < rc->qn && qcmp(rc, &rc->q[r], &rc->q[m]) < 0) m = r;
        if (m == i) return;
        QRow t = rc->q[i];
        rc->q[i] = rc->q[m];
        rc->q[m] = t;
        i = m;
    }
}

static bool enqueue(Rec *rc, const Value *vals) {
    if (rc->distinct) {
        distinct_key(&rc->key, vals, rc->ncols);
        if (hm_get(&rc->seen, rc->key.buf, rc->key.len, NULL)) return true;
        hm_put(&rc->seen, rc->key.buf, rc->key.len, NULL);
    }
    if (rc->qn - rc->qhead >= CTE_MAX_QUEUE) {
        db_error(rc->err, "too_complex", ERR_AT_STATEMENT, "recursive table %s has more than %d rows waiting", rc->c->name,
                 CTE_MAX_QUEUE);
        db_error_hint(rc->err, "end the recursion with a WHERE condition or a LIMIT inside the WITH");
        return false;
    }
    if (!rc->norder && rc->qhead > 0 && rc->qhead * 2 >= rc->qn) { /* FIFO: drop the taken front */
        memmove(rc->q, rc->q + rc->qhead, sizeof(QRow) * (rc->qn - rc->qhead));
        rc->qn -= rc->qhead;
        rc->qhead = 0;
    }
    if (rc->qn == rc->qcap) {
        rc->qcap = rc->qcap ? rc->qcap * 2 : 64;
        rc->q = xrealloc(rc->q, sizeof(QRow) * rc->qcap);
    }
    rc->q[rc->qn] = (QRow){row_new(rc->result, vals, 0), rc->seq++};
    if (rc->norder) heap_up(rc, rc->qn);
    rc->qn++;
    return true;
}

static Row *dequeue(Rec *rc) {
    if (!rc->norder) return rc->qhead < rc->qn ? rc->q[rc->qhead++].r : NULL;
    if (rc->qn == 0) return NULL;
    Row *r = rc->q[0].r;
    rc->q[0] = rc->q[--rc->qn];
    if (rc->qn) heap_down(rc, 0);
    return r;
}

/* Sink of the recursive selects: their rows go into the queue. */
static bool step_begin(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    Rec *rc = k->ud;
    if (ncols != rc->ncols) {
        return db_error(k->err, "syntax_error", ERR_AT_STATEMENT,
                        "SELECTs to the left and right of UNION do not have the same number of result columns");
    }
    return true;
}

static bool step_row(RowSink *k, const Value *vals) { return enqueue(k->ud, vals); }

/* The initial select's sink: a TableSink that also keeps the first
 * core's result names (the ORDER BY of the recursive select names them,
 * not the CTE's column list). */
typedef struct AnchorSink {
    TableSink ts;
    const char *const *names;
    int ncols;
} AnchorSink;

static bool anchor_begin(RowSink *k, int ncols, const char *const *names) {
    AnchorSink *as = k->ud;
    as->names = names;
    as->ncols = ncols;
    RowSink inner = *k;
    inner.ud = &as->ts;
    return table_sink_begin(&inner, ncols, names);
}

static bool anchor_row(RowSink *k, const Value *vals) {
    AnchorSink *as = k->ud;
    RowSink inner = *k;
    inner.ud = &as->ts;
    return table_sink_row(&inner, vals);
}

/* ORDER BY of the recursive select: result columns by number or by a
 * name of the first core's result (as for any compound). */
static bool resolve_order(Rec *rc, const Select *w, const char *const *names) {
    rc->ref = arena_alloc(&rc->db->stmt_arena, sizeof(int) * (size_t)(w->norder + 1));
    for (int i = 0; i < w->norder; i++) {
        const Expr *e = w->order[i].e;
        rc->ref[i] = -1;
        int64_t num;
        if (term_number(e, &num)) {
            if (num < 1 || num > rc->ncols) {
                return db_error(rc->err, "syntax_error", e->off,
                                "%d%s ORDER BY term out of range - should be between 1 and %d", i + 1, nth(i),
                                rc->ncols);
            }
            rc->ref[i] = (int)num - 1;
        } else if (e->kind == EX_COLUMN && !e->table) {
            for (int c = 0; c < rc->ncols && rc->ref[i] < 0; c++) {
                if (names && names[c] && ascii_casecmp_n(names[c], strlen(names[c]), e->name, strlen(e->name)) == 0) {
                    rc->ref[i] = c;
                }
            }
        }
        if (rc->ref[i] < 0) {
            return db_error(rc->err, "syntax_error", e->off,
                            "%d%s ORDER BY term does not match any column in the result set", i + 1, nth(i));
        }
    }
    rc->norder = w->norder;
    rc->ot = w->order;
    return true;
}

/* Runs the initial select: the cores before `first_step` (a compound of
 * them when there are several). */
static bool run_anchor(Db *db, const Cte *c, Select *first_step, RowSink *sink, EvalCtx *ctx) {
    Select *core = c->sel->compound;
    EvalCtx *outer = (EvalCtx *)c->outer;
    if (core->next == first_step) return run_select(db, core, sink, ctx->err, outer);
    Select *last = core;
    while (last->next != first_step) last = last->next;
    Select aw;
    memset(&aw, 0, sizeof aw);
    aw.compound = core;
    last->next = NULL;
    bool ok = run_select(db, &aw, sink, ctx->err, outer);
    last->next = first_step;
    return ok;
}

bool cte_is_recursive(const Cte *c) {
    const Select *w = c->sel;
    if (!c->recursive || !w->compound || !w->compound->next) return false;
    for (const Select *s = w->compound; s->next; s = s->next) {
        if (refs_cte(s->next, c->name)) return s->next_op == CO_UNION || s->next_op == CO_UNION_ALL;
        if (refs_cte(s, c->name)) return false;
    }
    return false;
}

/* One row out of the queue: added (or skipped for OFFSET) and given to
 * the recursive select(s). False on an error. rc->done when no row can
 * come any more. */
static bool gen_one(Rec *rc) {
    Cte *c = rc->c;
    Table *result = rc->result, *work = rc->work;
    if (rc->limit >= 0 && rc->added >= rc->limit) {
        rc->done = true;
        return true;
    }
    Row *r = dequeue(rc);
    if (!r) {
        rc->done = true;
        return true;
    }
    if (rc->skipped < rc->offset) {
        rc->skipped++;
    } else {
        if (result->rows.len >= CTE_MAX_ROWS) {
            row_unref(r);
            db_error(rc->err, "too_complex", ERR_AT_STATEMENT, "recursive table %s has more than %d rows", c->name, CTE_MAX_ROWS);
            db_error_hint(rc->err, "end the recursion with a WHERE condition or a LIMIT inside the WITH");
            return false;
        }
        table_insert(result, r->vals);
        rc->added++;
        if (rc->limit >= 0 && rc->added >= rc->limit) { /* the recursion stops at once */
            row_unref(r);
            rc->done = true;
            return true;
        }
    }
    /* the recursive select(s) with this row alone as the table */
    for (size_t i = 0; i < work->rows.len; i++) row_unref(work->rows.items[i]);
    work->rows.len = 0;
    work->last_rowid = 0;
    table_insert(work, r->vals);
    row_unref(r);
    RowSink step_sink = {.begin = step_begin, .row = step_row, .ud = rc, .err = rc->err};
    bool ok = true;
    c->working = work;
    CtesHidden hidden = ctes_hide(rc->db, c->scope); /* (also when the rows are made on demand) */
    for (Select *s = rc->first_step; s && ok; s = s->next) {
        ok = run_select(rc->db, s, &step_sink, rc->err, rc->parent);
        if (s->correlated) cte_reader_correlated(c, rc->reader);
    }
    c->working = NULL;
    ctes_show(rc->db, hidden);
    return ok;
}

void cte_gen_free(struct CteGen *rc) {
    if (!rc) return;
    for (size_t i = rc->norder ? 0 : rc->qhead; i < rc->qn; i++) row_unref(rc->q[i].r);
    free(rc->q);
    hm_free(&rc->seen);
    sb_free(&rc->key);
    free(rc);
}

bool cte_gen_more(Table *t, bool *ok) {
    Rec *rc = t->gen;
    size_t before = t->rows.len;
    while (*ok && !rc->done && t->rows.len == before) *ok = gen_one(rc);
    return *ok && t->rows.len > before;
}

Table *cte_recursive(Db *db, Cte *c, EvalCtx *ctx, bool lazy) {
    Select *w = c->sel;
    Select *before = w->compound;
    while (!refs_cte(before->next, c->name)) before = before->next;
    Rec *rc = xcalloc(1, sizeof *rc);
    rc->db = db;
    rc->c = c;
    rc->err = ctx->err;
    rc->parent = (EvalCtx *)c->outer;
    rc->reader = ctx;
    rc->first_step = before->next;
    rc->distinct = before->next_op == CO_UNION;
    rc->limit = -1;
    sb_init(&rc->key);
    hm_init(&rc->seen, false);
    bool ok = (!w->limit || eval_limit(ctx, w->limit, &rc->limit)) &&
              (!w->offset || eval_limit(ctx, w->offset, &rc->offset));
    if (rc->offset < 0) rc->offset = 0;
    AnchorSink as = {{db, NULL, c, false}, NULL, 0};
    RowSink sink = {.begin = anchor_begin, .row = anchor_row, .ud = &as, .err = ctx->err, .typed = true};
    if (ok) ok = run_anchor(db, c, rc->first_step, &sink, ctx);
    Table *result = as.ts.t;
    if (ok) {
        rc->result = result;
        rc->ncols = result->ncols;
        if (w->norder) ok = resolve_order(rc, w, as.names);
    }
    if (ok) {
        /* the initial rows move to the queue; the table becomes the result */
        for (size_t i = 0; i < result->rows.len && ok; i++) ok = enqueue(rc, result->rows.items[i]->vals);
        for (size_t i = 0; i < result->rows.len; i++) row_unref(result->rows.items[i]);
        result->rows.len = 0;
        result->last_rowid = 0;
        table_touch(result);
        rc->work = table_new(result->name);
        vec_push(&db->temps, rc->work);
        for (int i = 0; i < result->ncols; i++) table_add_column(rc->work, result->cols[i].name, "");
    }
    if (ok && lazy) { /* rows come as the scan asks for them (cte_gen_more) */
        result->gen = rc;
        return result;
    }
    while (ok && !rc->done) ok = gen_one(rc);
    cte_gen_free(rc);
    return ok ? result : NULL;
}
