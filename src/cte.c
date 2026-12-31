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
#include "select_int.h"
#include "astwalk.h"
#include "rows.h"

/* A recursion that does not end by itself is stopped here (its rows are
 * kept until the statement ends): by its rows, its steps that needed a
 * query of their own, or its memory. */
#define CTE_MAX_ROWS 10000000
#define CTE_MAX_STEPS 1000000
#define CTE_MAX_BYTES ((size_t)1 << 30)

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
    int *colls;             /* per column: how duplicates and the order see its texts */
    bool any_coll;
    /* the loop's state (kept between calls when rows come on demand) */
    EvalCtx *parent;
    EvalCtx *reader;        /* the query that asks for the rows */
    Select *first_step;
    Table *work;
    int64_t limit, offset, added, skipped;
    bool done;
    bool stepped, plain; /* the recursive selects ran (are bound); they are plain_step */
    size_t steps, bytes;
    bool reals;          /* it has columns of affinity REAL */
    Value *as_reals;
    bool batch;          /* the recursive select runs for many rows at once (batch_step) */
    RowBulk bulk;        /* (the rows of a long recursion lie together) */
    uint32_t step_off; /* where the recursive select that runs begins */
} Rec;

enum { FEW_ROWS = 256, BATCH = 4096 };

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
        if (!it->sub && !it->is_func && it->name && !it->schema && !it->real &&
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
        const int coll = t->e->kind == EX_COLLATE ? t->e->coll : rc->colls[rc->ref[i]];
        c = coll ? value_compare_coll(x, y, coll) : value_compare(x, y);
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

static bool too_long(Rec *rc, size_t n, const char *what) {
    db_error(rc->err, "too_complex", ERR_AT_STATEMENT, "recursive table %s has more than %zu %s", rc->c->name, n, what);
    db_error_hint(rc->err, "end the recursion with a WHERE condition or a LIMIT inside the WITH");
    return false;
}

static bool enqueue(Rec *rc, const Value *vals) {
    if (rc->reals) vals = as_reals(rc->result, vals, &rc->as_reals, &rc->db->stmt_arena);
    if (rc->distinct) {
        compound_key(&rc->key, &rc->db->stmt_arena, vals, rc->ncols, rc->colls, rc->any_coll);
        if (hm_get(&rc->seen, rc->key.buf, rc->key.len, NULL)) return true;
        hm_put(&rc->seen, rc->key.buf, rc->key.len, NULL);
    }
    rc->bytes += sizeof(Row) + sizeof(Value) * (size_t)rc->ncols;
    for (int i = 0; i < rc->ncols; i++) {
        if (vals[i].type == VT_TEXT || vals[i].type == VT_BLOB || vals[i].type == VT_VECTOR) rc->bytes += vals[i].n * (vals[i].type == VT_VECTOR ? 4ull : 1ull);
    }
    if (rc->bytes > CTE_MAX_BYTES) return too_long(rc, CTE_MAX_BYTES >> 20, "MB");
    if (!rc->norder && rc->qhead > 0 && rc->qhead * 2 >= rc->qn) { /* FIFO: drop the taken front */
        memmove(rc->q, rc->q + rc->qhead, sizeof(QRow) * (rc->qn - rc->qhead));
        rc->qn -= rc->qhead;
        rc->qhead = 0;
    }
    if (rc->qn == rc->qcap) {
        rc->qcap = rc->qcap ? rc->qcap * 2 : 64;
        rc->q = xrealloc(rc->q, sizeof(QRow) * rc->qcap);
    }
    rc->q[rc->qn] = (QRow){row_new_bulk(rc->seq < FEW_ROWS ? NULL : &rc->bulk, rc->result, vals, 0), rc->seq++};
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
        return db_error(k->err, "syntax_error", rc->step_off,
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
    const bool ok = table_sink_begin(&inner, ncols, names);
    as->ts.reals = false; /* (all selects decide: give_types) */
    return ok;
}

static bool anchor_row(RowSink *k, const Value *vals) {
    AnchorSink *as = k->ud;
    RowSink inner = *k;
    inner.ud = &as->ts;
    return table_sink_row(&inner, vals);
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
    if (!w->compound || !w->compound->next) return false; /* (the word RECURSIVE is not needed, as in SQLite) */
    for (const Select *s = w->compound; s->next; s = s->next) {
        if (refs_cte(s, c->name)) return false;
        if (!refs_cte(s->next, c->name)) continue;
        /* from here on all selects are recursive, by the same operator */
        const CompoundOp op = s->next_op;
        for (; s->next; s = s->next) {
            if (s->next_op != op || !refs_cte(s->next, c->name)) return false;
        }
        return op == CO_UNION || op == CO_UNION_ALL;
    }
    return false;
}

/* Is s, bound, no more than expressions on the recursive table's row? Then
 * a step evaluates them and needs no query: what most recursions are (a
 * series of numbers or dates, splitting a text). */
static bool plain_step(const Cte *c, const Select *s) {
    if (s->nfrom != 1 || !refs_cte(s, c->name) || s->ngroup || s->having || s->distinct || s->norder || s->limit || s->offset ||
        s->outer_aggs || s->nwin || !s->res || expr_has_subquery(s->where)) {
        return false;
    }
    for (int i = 0; i < s->nres; i++) {
        if (expr_has_subquery(s->res[i]) || has_aggregate(s->res[i]) || has_window(s->res[i])) return false;
    }
    return true;
}

static bool run_plain(Rec *rc, const Row *r) {
    Source src = {.t = rc->work, .name = rc->c->name};
    SourceList sl = {&src, 1, rc->ncols + 1};
    EvalCtx ctx;
    eval_ctx_for(&ctx, rc->db, &sl, rc->err);
    ctx.parent = rc->parent;
    ctx.row = r->vals;
    ctx.rowid = 1;
    Value few[16], *vals = rc->ncols <= 16 ? few : arena_alloc(ctx.arena, sizeof *vals * (size_t)rc->ncols);
    for (const Select *s = rc->first_step; s; s = s->next) {
        if (s->where) {
            bool yes;
            if (!eval_test(&ctx, s->where, false, &yes)) return false;
            if (!yes) continue;
        }
        for (int i = 0; i < s->nres; i++) {
            if (!eval_expr(&ctx, s->res[i], &vals[i])) return false;
        }
        if (!enqueue(rc, vals)) return false;
    }
    return true;
}

/* r goes into the result, which takes over the reference. */
static void add_row(Table *result, Row *r) {
    r->rowid = ++result->last_rowid;
    rows_push(result, r);
    table_touch_grown(result, 1);
}

/* r, out of the queue, is added to the result, or skipped for OFFSET.
 * rc->done when the recursion stops with it; false on an error. */
static bool take_row(Rec *rc, Row *r) {
    Table *result = rc->result;
    if (rc->skipped < rc->offset) {
        rc->skipped++;
        r->rowid = ++result->last_rowid;
        return true;
    }
    if (result->rows.len >= CTE_MAX_ROWS) return too_long(rc, CTE_MAX_ROWS, "rows");
    row_ref(r);
    add_row(result, r);
    rc->added++;
    rc->done = rc->limit >= 0 && rc->added >= rc->limit;
    return true;
}

/* May the recursive select s run for many rows of the queue at once? It
 * gives the same rows in the same order as run for one after the other if
 * the recursive table is its outermost loop (as it was for the first row;
 * then it is kept there) and nothing in it sees which rows come together. */
static bool batch_step(const Rec *rc, Select *s) {
    const char *name = rc->c->name;
    if (rc->norder || s->next || s->ngroup || s->having || s->distinct || s->norder || s->limit || s->offset || s->outer_aggs ||
        s->nwin || s->nested || s->nfrom < 2 || !s->res || s->outermost < 1 || s->outermost > s->nfrom) {
        return false;
    }
    FromItem *own = &s->from[s->outermost - 1];
    if (own->sub || own->is_func || !own->name || ascii_casecmp_n(own->name, strlen(own->name) + 1, name, strlen(name) + 1) != 0 ||
        own->join == JOIN_LEFT) {
        return false;
    }
    for (int i = 0; i < s->nfrom; i++) {
        const FromItem *it = &s->from[i];
        if (it->join == JOIN_RIGHT || it->join == JOIN_FULL || it->lateral || expr_reads_table(it->on, name)) return false;
        if (it != own && (it->sub ? select_reads_table(it->sub, name) : it->name && ascii_casecmp_n(it->name, strlen(it->name) + 1, name, strlen(name) + 1) == 0)) {
            return false;
        }
    }
    if (expr_reads_table(s->where, name)) return false;
    for (int i = 0; i < s->nres; i++) {
        if (expr_reads_table(s->res[i], name) || has_aggregate(s->res[i]) || has_window(s->res[i])) return false;
    }
    own->leads = true;
    return true;
}

/* What SQLite does not let recursive selects do: read the table twice (each
 * step has only the rows of the step before), aggregates and windows. */
static bool steps_allowed(const Cte *c, const Select *s, DbError *err) {
    for (; s; s = s->next) {
        int refs = 0;
        bool deeper = expr_reads_table(s->where, c->name) || expr_reads_table(s->having, c->name);
        bool grouped = s->ngroup || s->having, windows = false;
        for (int i = 0; i < s->nfrom; i++) {
            const FromItem *it = &s->from[i];
            refs += !it->sub && !it->is_func && !it->schema && it->name && ascii_casecmp_n(it->name, strlen(it->name) + 1, c->name, strlen(c->name) + 1) == 0;
            deeper = deeper || (it->sub && select_reads_table(it->sub, c->name)) || expr_reads_table(it->on, c->name);
            for (int k = 0; k < it->nargs; k++) deeper = deeper || expr_reads_table(it->args[k], c->name);
        }
        for (int i = 0; i < s->ncols; i++) {
            deeper = deeper || expr_reads_table(s->cols[i].e, c->name);
            grouped = grouped || has_aggregate(s->cols[i].e);
            windows = windows || has_window(s->cols[i].e);
        }
        if (refs > 1) return db_error(err, "syntax_error", s->off, "multiple references to recursive table: %s", c->name);
        if (deeper) return db_error(err, "syntax_error", s->off, "multiple recursive references: %s", c->name);
        if (windows) return db_error(err, "syntax_error", s->off, "cannot use window functions in recursive queries");
        if (grouped) return db_error(err, "syntax_error", s->off, "recursive aggregate queries not supported");
    }
    return true;
}

/* The recursive select(s) with the rows of rc->work as the table. */
static bool run_steps(Rec *rc, RowSink *sink) {
    Cte *c = rc->c;
    bool ok = true;
    c->working = rc->work;
    CtesHidden hidden = ctes_hide(rc->db, c->scope); /* (also when the rows are made on demand) */
    for (Select *s = rc->first_step; s && ok; s = s->next) {
        rc->step_off = s->off;
        s->part_again = !rc->db->dry;
        ok = select_run(rc->db, s, sink, rc->err, rc->parent);
        if (s->correlated) cte_reader_correlated(c, rc->reader);
    }
    c->working = NULL;
    ctes_show(rc->db, hidden);
    return ok || !rc->err->set;
}

/* The columns' affinities, as SQLite's: all selects decide them together, so
 * the recursive ones bind first, without rows (id of `SELECT 2 UNION ALL
 * SELECT t.id FROM t JOIN r …` is t.id's, but for a TEXT one). */
static bool give_types(Rec *rc) {
    Cte *c = rc->c;
    Table *of[2] = {rc->work, rc->result};
    if (!c->affs) {
        Db *db = rc->db;
        __typeof__(db->plan) plan = db->plan;
        for (int i = 0; i < rc->ncols; i++) rc->work->cols[i].aff = (Affinity)(OWN_COLUMN + i);
        RowSink sink = {.begin = step_begin, .row = step_row, .ud = rc, .err = rc->err};
        db->plan = NULL;
        db->dry++;
        const bool ok = run_steps(rc, &sink);
        db->dry--;
        db->plan = plan;
        if (!ok) return false;
        c->affs = arena_alloc(&db->stmt_arena, sizeof(int) * (size_t)(rc->ncols + 1));
        compound_affinities(c->sel->compound, rc->ncols, c->affs, &db->stmt_arena);
    }
    for (int i = 0; i < rc->ncols; i++) {
        for (int k = 0; k < 2; k++) {
            rc->reals |= c->affs[i] == AFF_REAL;
            of[k]->cols[i].no_aff = c->affs[i] < 0;
            of[k]->cols[i].aff = c->affs[i] < 0 ? AFF_NONE : (Affinity)c->affs[i];
        }
    }
    return true;
}

/* What the queue goes by, now that all selects are bound: ORDER BY's
 * columns and the collations. */
static bool order_of(Rec *rc, const Select *w, const char *const *names) {
    Arena *a = &rc->db->stmt_arena;
    rc->colls = compound_colls(w->compound, rc->ncols, a);
    for (int i = 0; i < rc->ncols; i++) rc->any_coll |= rc->colls[i] != 0;
    rc->ref = arena_alloc(a, sizeof(int) * (size_t)(w->norder + 1));
    if (!compound_terms(&rc->db->stmt_arena, w, rc->ncols, names, rc->ref, rc->err)) return false;
    return true;
}

/* SQLite expects as many rows as one step gives (of a table of any size);
 * for UNION an eighth of them, as for DISTINCT. LIMIT stands for the last
 * recursive select alone. */
static short rows_expected(const Rec *rc) {
    short all = 0;
    for (const Select *s = rc->first_step; s; s = s->next) {
        short e = s->expected;
        if (e && rc->distinct) e = (short)(e - 30);
        if (!s->next) e = expected_limit(e, rc->c->sel->limit);
        all = s == rc->first_step ? e : expected_sum(all, e);
    }
    return all;
}

/* One row out of the queue, or many: added (or skipped for OFFSET) and
 * given to the recursive select(s). False on an error. rc->done when no
 * row can come any more. */
static bool gen_more(Rec *rc) {
    Cte *c = rc->c;
    Table *work = rc->work;
    if (rc->limit >= 0 && rc->added >= rc->limit) {
        rc->done = true;
        return true;
    }
    if (rc->plain) {
        Row *r = dequeue(rc);
        rc->done = !r;
        if (!r) return true;
        const bool fine = take_row(rc, r) && (rc->done || run_plain(rc, r));
        row_unref(r);
        return fine;
    }
    for (size_t i = 0; i < work->rows.len; i++) row_unref(work->rows.items[i]);
    work->rows.len = 0;
    const size_t most = rc->batch ? BATCH : 1;
    for (Row *r; work->rows.len < most && (r = dequeue(rc));) {
        rows_push(work, r);
        if (!take_row(rc, r)) return false;
        if (rc->done) return true; /* (at once: LIMIT) */
    }
    table_touch(work);
    if (!work->rows.len) {
        rc->done = true;
        return true;
    }
    if (rc->steps++ >= CTE_MAX_STEPS) return too_long(rc, CTE_MAX_STEPS, "steps");
    RowSink step_sink = {.begin = step_begin, .row = step_row, .ud = rc, .err = rc->err, .typed = !rc->stepped};
    const bool ok = run_steps(rc, &step_sink);
    if (ok && !rc->stepped) {
        rc->result->expected = rows_expected(rc);
        rc->stepped = rc->plain = true;
        for (const Select *s = rc->first_step; s; s = s->next) rc->plain = rc->plain && plain_step(c, s);
        rc->batch = !rc->plain && batch_step(rc, rc->first_step);
    }
    return ok;
}

void cte_gen_free(struct CteGen *rc) {
    if (!rc) return;
    for (size_t i = rc->norder ? 0 : rc->qhead; i < rc->qn; i++) row_unref(rc->q[i].r);
    free(rc->q);
    row_bulk_end(&rc->bulk);
    hm_free(&rc->seen);
    sb_free(&rc->key);
    free(rc);
}

void cte_gen_reader(Table *t, EvalCtx *reader) {
    Rec *rc = t->gen;
    if (rc) rc->reader = reader, rc->err = reader->err;
}

bool cte_gen_more(Table *t, bool *ok) {
    Rec *rc = t->gen;
    size_t before = t->rows.len;
    while (*ok && !rc->done && t->rows.len == before) *ok = gen_more(rc);
    return *ok && t->rows.len > before;
}

Table *cte_recursive(Db *db, Cte *c, EvalCtx *ctx, bool lazy) {
    Select *w = c->sel;
    Select *before = w->compound;
    while (!refs_cte(before->next, c->name)) before = before->next;
    if (!before->next->step && !steps_allowed(c, before->next, ctx->err)) return NULL; /* (asked once: views' tables of that name may be in it by now) */
    Rec *rc = xcalloc(1, sizeof *rc);
    rc->db = db;
    rc->c = c;
    rc->err = ctx->err;
    rc->parent = (EvalCtx *)c->outer;
    rc->reader = ctx;
    rc->first_step = before->next;
    for (Select *s = rc->first_step; s; s = s->next) s->step = true, s->ready = NULL; /* (it was for another table of the rows of a step) */
    rc->distinct = before->next_op == CO_UNION;
    rc->norder = w->norder;
    rc->ot = w->order;
    rc->limit = -1;
    sb_init(&rc->key);
    hm_init(&rc->seen, false);
    bool ok = (!w->limit || eval_limit(ctx, w->limit, &rc->limit)) &&
              (!w->offset || eval_limit(ctx, w->offset, &rc->offset));
    if (rc->offset < 0) rc->offset = 0;
    if (w->compound->next == rc->first_step) w->compound->part_again = !db->dry;
    AnchorSink as = {.ts = {.db = db, .cte = c}};
    RowSink sink = {.begin = anchor_begin, .row = anchor_row, .ud = &as, .err = ctx->err, .typed = true};
    if (ok) ok = run_anchor(db, c, rc->first_step, &sink, ctx);
    row_bulk_end(&as.ts.rows);
    Table *result = as.ts.t;
    if (ok) {
        rc->result = result;
        rc->ncols = result->ncols;
    }
    if (ok) {
        rc->work = table_new(result->name);
        rc->work->of_step = true;
        vec_push(&db->temps, rc->work);
        for (int i = 0; i < result->ncols; i++) {
            table_add_column(rc->work, result->cols[i].name, "");
            rc->work->cols[i].coll = result->cols[i].coll;
        }
        ok = give_types(rc) && order_of(rc, w, as.names);
    }
    if (ok) {
        /* the initial rows move to the queue; the table becomes the result */
        for (size_t i = 0; i < result->rows.len && ok; i++) ok = enqueue(rc, result->rows.items[i]->vals);
        for (size_t i = 0; i < result->rows.len; i++) row_unref(result->rows.items[i]);
        result->rows.len = 0;
        result->last_rowid = 0;
        table_touch(result);
    }
    if (ok && lazy) { /* rows come as the scan asks for them (cte_gen_more) */
        result->gen = rc;
        return result;
    }
    while (ok && !rc->done) ok = gen_more(rc);
    if (ok) result->again = rc;
    else cte_gen_free(rc);
    return ok ? result : NULL;
}

bool cte_can_again(const Cte *c, const Table *t) {
    const Rec *rc = t->gen ? t->gen : t->again;
    int own = 0; /* (each step reads it, too) */
    for (const Select *s = rc ? rc->first_step : NULL; s; s = s->next) own++;
    return rc && rc->c == c && c->table == t && c->reads == own + 1 && cte_correlated(c) && c->sel->compound->next == rc->first_step && select_ready(c->sel->compound);
}

bool cte_again(Cte *c, Table *t, EvalCtx *ctx) {
    Rec *rc = t->gen ? t->gen : t->again;
    const Select *w = c->sel;
    Db *db = rc->db;
    for (size_t i = rc->norder ? 0 : rc->qhead; i < rc->qn; i++) row_unref(rc->q[i].r);
    for (size_t i = 0; i < rc->work->rows.len; i++) row_unref(rc->work->rows.items[i]);
    rc->work->rows.len = rc->qn = rc->qhead = 0;
    row_bulk_end(&rc->bulk);
    if (rc->seen.len) {
        hm_free(&rc->seen);
        hm_init(&rc->seen, false);
    }
    rc->err = ctx->err;
    rc->parent = (EvalCtx *)c->outer;
    rc->reader = ctx;
    rc->limit = -1;
    rc->offset = rc->added = rc->skipped = 0;
    rc->seq = rc->steps = rc->bytes = 0;
    rc->done = false;
    t->last_rowid = 0;
    table_touch(t);
    if ((w->limit && !eval_limit(ctx, w->limit, &rc->limit)) || (w->offset && !eval_limit(ctx, w->offset, &rc->offset))) return false;
    if (rc->offset < 0) rc->offset = 0;
    c->busy = true;
    CtesHidden hidden = ctes_hide(db, c->scope);
    RowSink sink = {.begin = step_begin, .row = step_row, .ud = rc, .err = ctx->err, .typed = true};
    rc->step_off = w->compound->off;
    bool ok = select_run(db, w->compound, &sink, ctx->err, rc->parent) || !ctx->err->set;
    while (ok && !t->gen && !rc->done) ok = gen_more(rc);
    ctes_show(db, hidden);
    c->busy = false;
    c->table = t;
    return ok;
}
