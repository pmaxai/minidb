/* SELECT pipeline: see exec_int.h. */
#include "select_int.h"
#include "colindex.h"

#include <math.h>
#include <string.h>

static const char *result_name(const ResultCol *rc) {
    if (rc->alias) return rc->alias;
    if (rc->e->as) return rc->e->as; /* (a folded subquery's column) */
    if (rc->e->kind == EX_COLUMN) return rc->e->name; /* binding set the table's spelling */
    if (rc->e->kind == EX_FTS_AUX && rc->e->fts_fn == FTS_FN_RANK) return "rank"; /* hidden column */
    return rc->text;
}

bool term_number(const Expr *e, int64_t *n) {
    if (e->kind == EX_UNARY && (e->op == OP_POS || e->op == OP_NEG) && e->a && term_number(e->a, n)) {
        if (e->op == OP_NEG) *n = -*n;
        return true;
    }
    if (e->kind != EX_LITERAL || e->lit.type != VT_INT || e->truefalse || e->bound) return false;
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
        Expr *core = e; /* a column number or alias may carry a COLLATE (SQLite skips it to find them) */
        while (core->kind == EX_COLLATE && core->a) core = core->a;
        ref[i] = -1;
        int64_t num;
        if (term_number(core, &num)) {
            if (num < 1 || num > ncols) {
                return db_error(err, "syntax_error", e->off,
                                "%d%s ORDER BY term out of range - should be between 1 and %d", i + 1, nth(i), ncols);
            }
            ref[i] = (int)num - 1;
        } else if (core->kind == EX_COLUMN && !core->table) {
            for (int c = 0; c < ncols; c++) {
                const char *al = rcs[c].alias;
                if (al && ascii_casecmp_n(al, strlen(al), core->name, strlen(core->name)) == 0) {
                    ref[i] = c;
                    break;
                }
            }
        }
        if (ref[i] >= 0) { /* sorted under the COLLATE, else the result expression's collation */
            if (e == core) e->coll = expr_collation(rcs[ref[i]].e);
            continue;
        }
        /* inside an expression, a name that is no column may be a result
         * alias (SQLite: ORDER BY y * -1 with … AS y) */
        BindScope scope = *base;
        scope.aliases = rcs;
        scope.nalias = ncols;
        if (!bind_scoped(e, &scope, err)) return false;
        /* written out again (ORDER BY vec_distance_cosine(emb, '[…]'), or
         * count(*), next to the same in the result): computed once */
        for (int c = 0; c < ncols && e->kind != EX_COLUMN && e->kind != EX_LITERAL; c++) {
            if (!expr_same(e, rcs[c].e)) continue;
            ref[i] = c;
            break;
        }
    }
    return true;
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

/* Nothing keeps a row once its values are computed (Scan.can_stream). */
static bool no_row_kept(const Select *s, const ResultCol *rcs, int ncols) {
    bool embeds = false; /* (rows wait in batches then) */
    for (int i = 0; i < ncols && !embeds; i++) embeds = embed_calls_in(rcs[i].e);
    for (int i = 0; i < s->norder && !embeds; i++) embeds = embed_calls_in(s->order[i].e);
    return !embeds;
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

/* The first `most` rows of a join in the order of a distance or rank of one
 * of its tables (jointopk.c), in c: 1, or 0 if not so, -1 on an error. */
static int join_topk(Select *s, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx, int64_t most, Collector *c) {
    const SourceList *sl = ctx->scope;
    JoinTopk j;
    Scan sc;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    Score one;
    const Expr *own = NULL;
    double share = 0.5;
    if (sl->n == 1 && (e->kind == EX_COLUMN || !score_of(ctx, e, &one))) return 0;
    scan_init(&sc, sl, s->from, ctx);
    const bool late = sl->n == 1 && (one.in->kind == EX_FTS_AUX ? scan_rank_late(&sc, s->where, &own) : scan_vec_late(&sc, s->where, one.in, &own, &share));
    if (sl->n == 1 && !late && !one.n) return 0;
    if (!join_topk_plan(&j, &sc, e, &s->order[0], most) || !no_row_kept(s, rcs, ncols)) return 0;
    j.exact = j.exact || c->keep;
    j.late = late;
    j.own = own;
    if (late) j.take = (size_t)((double)most * 1.5 / share) + 32;
    else if (sl->n == 1) j.take = (size_t)most + 8; /* (a few may go again: jointopk.c drop_last) */
    for (;; j.take *= 8) {
        bool all, ok = true;
        if (j.take > j.rows / 8 || !join_topk_round(&j, &sc, s, &all)) return sc.failed ? -1 : 0;
        while (ok && scan_next(&sc, &ok)) {
            bool keep = true;
            if (!sc.exact) ok = where_ok(ctx, s->where, &keep);
            if (ok && keep) ok = collect_row(c);
        }
        if (!ok) return -1;
        if (all || (int64_t)c->rows.len >= most) {
            plan_note(ctx->db, "USE TEMP B-TREE FOR ORDER BY");
            return 1;
        }
        const int keep = c->keep;
        collector_free(c); /* too few came through the join */
        collector_init(c, s, rcs, ncols, ref, ctx, most, 0);
        if (keep) collector_keep(c, keep - 1);
        scan_init(&sc, sl, s->from, ctx);
    }
}

/* keep: the rows themselves are the result (collector_keep, ncols 0). */
static bool select_buffered(Select *s, const SourceList *sl, ResultCol *rcs, int ncols, int *ref, EvalCtx *ctx,
                            int64_t limit, int64_t offset, RowSink *sink, bool keep) {
    Collector c;
    collector_init(&c, s, rcs, ncols, ref, ctx, limit, offset);
    if (keep) collector_keep(&c, sl->n > 1 ? sl->width : 0);
    bool ok = true;
    if (sl->n && limit > 0 && limit < INT64_MAX - offset && !s->distinct) {
        const int got = join_topk(s, rcs, ncols, ref, ctx, limit + offset, &c);
        if (got) {
            ok = got > 0 && collector_finish(&c, limit, offset, sink);
            collector_free(&c);
            return ok;
        }
    }
    Scan sc;
    scan_init(&sc, sl, s->from, ctx);
    if (limit >= 0 && limit < INT64_MAX - offset && !s->distinct && sl->n == 1) {
        const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
        if (e->kind == EX_COLUMN && e->depth == 0 && (e->col == -1 || e->col == sl->src[0].t->ipk)) {
            sc.first_rows = limit + offset; /* ORDER BY the rowid */
            sc.last_rows = s->order[0].desc;
            sc.order_rowid = true;
        } else if (!s->order[0].nulls) {
            const int coll = expr_collation(e);
            while (e->kind == EX_COLLATE) e = e->a;
            if (e->kind == EX_COLUMN && e->depth == 0) {
                sc.first_rows = limit + offset;
                sc.last_rows = s->order[0].desc;
                sc.order_by = e->col;
                sc.order_coll = coll;
            }
        }
    }
    if (limit >= 0 && limit < INT64_MAX - offset && !s->distinct && !s->order[0].desc) {
        sc.topk_last = s->order[0].nulls == 2;
        sc.topk_e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
        sc.topk_k = limit + offset;
    }
    sc.topk_exact = keep;
    sc.can_stream = !keep && no_row_kept(s, rcs, ncols);
    if (sl->n == 1 && any_desc(s)) { /* (walked backwards, an index decides the order of ties: presorted_scan) */
        const Table *t = sl->src[0].t;
        if (t->indexes.len || t->keys.len) sc.can_stream = false;
    }
    scan_narrow(&sc, s->where);
    scan_covering(&sc, s);
    const int64_t most = limit > INT64_MAX - offset ? INT64_MAX : limit + offset; /* LIMIT 9223372036854775807 OFFSET 3 */
    if (limit >= 0 && !scan_rank_topk(&sc, s, rcs, ref, most)) ok = false;
    if (ok && limit >= 0 && !scan_vec_topk(&sc, s, rcs, ref, most)) ok = false;
    bool presorted = ok && limit >= 0 && presorted_index(s, sl, rcs, ref, &sc, ctx);
    if (ok && limit >= 0 && !presorted && !scan_col_topk(&sc, s, rcs, ref, most)) ok = false;
    /* DESC also without LIMIT: ties then come as from SQLite's index walk */
    presorted = presorted || (ok && (limit >= 0 || any_desc(s)) && presorted_scan(s, sl, rcs, ref, &sc, ctx));
    EmbedRows er;
    er_init(&er, s, sl, rcs, ncols, true, ctx);
    bool all = false;
    const int prefix = ok && !presorted && limit > 0 && c.k && !er.on ? sorted_prefix(s, sl, rcs, ref, &sc, ctx, most, &all) : 0;
    presorted = presorted || all;
    const bool first = ok && !presorted && limit > 0 && !er.on && distinct_first(s, rcs, ncols, ref, &sc, most);
    if (presorted && !s->distinct) collector_sorted(&c);
    if (s->distinct) plan_note(ctx->db, "USE TEMP B-TREE FOR DISTINCT");
    if (s->norder && !presorted) {
        const int rest = s->norder - prefix;
        if (!prefix) plan_note(ctx->db, "USE TEMP B-TREE FOR ORDER BY");
        else if (rest == 1) plan_note(ctx->db, "USE TEMP B-TREE FOR LAST TERM OF ORDER BY");
        else plan_note(ctx->db, "USE TEMP B-TREE FOR LAST %d TERMS OF ORDER BY", rest);
    }
    int64_t kept = 0;
    if (presorted && limit >= 0) { /* the rows before OFFSET need no values */
        kept = -offset;
        offset = 0;
        if (!s->where || sc.exact) kept += scan_skip(&sc, -kept);
    }
    while (ok && scan_next(&sc, &ok)) {
        bool pass = true;
        if (!sc.exact) ok = where_ok(ctx, s->where, &pass);
        if (ok && pass) {
            if (kept < 0) {
                kept++;
                continue;
            }
            if (er.on) {
                er_push(&er, ctx);
                if (er.n == EMBED_ROWS) ok = er_flush(&er, s, rcs, ncols, true, ctx, collect_one, &c);
            } else {
                ok = collect_row(&c);
            }
            /* rows arrive in ORDER BY order: the first ones are the answer */
            if (presorted && limit >= 0 && ++kept >= limit) break;
            if (prefix && ok && collector_past(&c, prefix)) break;
            if (first && (int64_t)c.rows.len >= most) break;
        }
    }
    if (ok) ok = er_flush(&er, s, rcs, ncols, true, ctx, collect_one, &c);
    if (ok) ok = collector_finish(&c, limit, offset, sink);
    collector_free(&c);
    return ok;
}

static bool kept_row(RowSink *k, const Value *vals) {
    vec_push((WinRows *)k->ud, ((WinRow){(const Value *)(const void *)vals[1].u.s, vals[0].u.i, NULL}));
    return true;
}

/* s as a query of nothing but its rows, in another order. */
static Select *ordered_by(const Select *s, const OrderTerm *by, int nby, int **ref, Arena *a) {
    Select *t = arena_alloc(a, sizeof *t);
    *t = *s;
    t->order = arena_alloc(a, sizeof *by * (size_t)(nby + 1));
    if (nby) memcpy(t->order, by, sizeof *by * (size_t)nby);
    t->norder = nby;
    t->distinct = false;
    t->limit = t->offset = NULL;
    t->plan = NULL;
    *ref = arena_alloc(a, sizeof(int) * (size_t)(nby + 1));
    for (int i = 0; i < nby; i++) (*ref)[i] = -1;
    return t;
}

bool select_first_rows(const Select *s, const SourceList *sl, EvalCtx *ctx, const OrderTerm *by, int nby, int64_t k, WinRows *rows) {
    int *ref;
    Select *t = ordered_by(s, by, nby, &ref, ctx->arena);
    RowSink sink = {.row = kept_row, .ud = rows, .err = ctx->err};
    Select *was = ctx->sel; /* (the planner asks it for the order) */
    if (was == s) ctx->sel = t;
    const bool ok = select_buffered(t, sl, NULL, 0, ref, ctx, k, 0, &sink, true);
    ctx->sel = was;
    return ok;
}

void scan_to_sort(Scan *sc, const Select *s, const SourceList *sl, EvalCtx *ctx, const OrderTerm *by, int nby) {
    int *ref;
    Select *t = ordered_by(s, by, nby, &ref, ctx->arena), *was = ctx->sel;
    if (was == s) ctx->sel = t;
    scan_init(sc, sl, s->from, ctx);
    scan_narrow(sc, s->where);
    scan_covering(sc, t);
    if (any_desc(t)) presorted_scan(t, sl, NULL, ref, sc, ctx);
    ctx->sel = was;
}

/* The window functions of e (window.c), numbered. */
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
    if (v.type != VT_INT && ctx->db && ((Db *)ctx->db)->dry) v = v_int(0); /* (no values yet: prepare, LIMIT ?) */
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

/* VALUES (…), …: columns column1, column2, … */
static bool run_values(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    Arena *a = &db->stmt_arena;
    s->expected = expected_rows(1);
    if (s->nvalues > 1) s->expected = (short)(s->expected + (s->nvalues < 200 ? s->nvalues : 200)); /* (SQLite takes their number for its logarithm) */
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
    if (s->nvalues) { /* SQLite: the columns' affinities are the last row's (as a compound's last core) */
        s->res0 = s->values[s->nvalues - 1][0];
        s->res = (const Expr *const *)s->values[s->nvalues - 1];
        s->nres = n;
    }
    return db->dry || more;
}

static bool run_query(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer);

/* Queries running inside each other (subqueries, CTEs materialized for
 * other CTEs): each level is several large executor frames, so a chain
 * of thousands of CTEs each reading the one before would overflow the
 * stack. */
enum { RUN_MAX_DEPTH = 400 };
static _Thread_local int run_depth;

static bool run_select_in(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    s->ran = true;
    if (!s->nctes) return run_query(db, s, sink, err, outer);
    size_t depth = db->ctes.len;
    ctes_push(db, s->ctes, s->nctes, outer);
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
    const bool memo = db->memo;
    if (!run_depth && !outer) db->memo = true; /* (a DML statement's subqueries read data that it changes) */
    run_depth++;
    bool ok = run_select_in(db, s, sink, err, outer);
    run_depth--;
    db->memo = memo;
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

/* Column c of source k as a result column; merged: as `*` shows it if a
 * RIGHT / FULL JOIN's USING merged it (the coalesce), not itself. */
static ResultCol star_column(Arena *a, const SourceList *sl, int k, int c, bool merged, uint32_t off) {
    const Source *src = &sl->src[k];
    ResultCol x = {0};
    x.e = arena_alloc(a, sizeof(Expr));
    x.e->kind = EX_COLUMN;
    x.e->off = off;
    x.e->star = 1 + c;
    x.e->star_src = k;
    x.e->name = src->t->cols[c].name;
    x.e->table = merged && src->using_k && src->using_k[c] ? NULL : src->name;
    x.text = src->t->cols[c].name;
    return x;
}

/* Appends one result column per column of source k: for * (table NULL),
 * or table.* */
static void expand_source(Arena *a, const SourceList *sl, int k, const char *table, uint32_t off, void *vcols) {
    VEC(ResultCol) *cols = vcols;
    const Source *src = &sl->src[k];
    for (int c = 0; src->flat && c < src->flat->ncols; c++) {
        const ResultCol x = {.e = flat_column(src->flat, c, off, off, 0), .text = src->flat->names[c]};
        vec_push(cols, x);
    }
    if (src->flat || src->part) return;
    for (int c = 0; c < src->t->ncols; c++) {
        if (!table && src->hidden && src->hidden[c]) continue;
        if (table && src->from &&
            (src->kind[c] == NEST_ROWID || !src->from[c] || ascii_casecmp_n(table, strlen(table), src->from[c], strlen(src->from[c])))) {
            continue;
        }
        vec_push(cols, star_column(a, sl, k, c, !table, off));
    }
}

static bool uses_name(const FromItem *it, const char *name) {
    for (int u = 0; u < it->nusing; u++) {
        if (ascii_casecmp_n(it->using_cols[u], strlen(it->using_cols[u]), name, strlen(name)) == 0) return true;
    }
    return false;
}

/* The result columns of a bracketed join: everything a name can reach,
 * with the table it is reached by (Select.nest_from, nest_kind). As
 * SQLite's `*` shows them, columns merged by USING or NATURAL come before
 * the others of the table on its left. */
static void expand_nested(Arena *a, Select *s, const SourceList *sl, uint32_t off, void *vcols) {
    VEC(ResultCol) *cols = vcols;
    VEC(const char *) from = {0};
    VEC(unsigned char) kind = {0};
    for (int k = 0; k < sl->n; k++) {
        const Source *src = &sl->src[k];
        const FromItem *next = s->brackets && k + 1 < sl->n ? &s->from[k + 1] : NULL;
        for (int u = 0; next && u < next->nusing; u++) {
            bool before = false;
            for (int j = 1; j <= k && !before; j++) before = uses_name(&s->from[j], next->using_cols[u]);
            for (int j = 0; j <= k && !before; j++) {
                const int c = source_column(&sl->src[j], NULL, next->using_cols[u], 0);
                if (c < 0) continue;
                vec_push(cols, star_column(a, sl, j, c, true, off));
                vec_push(&from, NULL);
                vec_push(&kind, NEST_SEEN);
                break;
            }
        }
        for (int c = 0; c < src->t->ncols; c++) {
            const char *table = src->from ? src->from[c] : *src->name ? src->name : NULL;
            unsigned char as = src->from ? src->kind[c] : NEST_SEEN;
            if (as == NEST_SEEN && s->brackets &&
                ((next && uses_name(next, src->t->cols[c].name)) || (k > 0 && uses_name(&s->from[k], src->t->cols[c].name)))) {
                as = NEST_NAMED;
            }
            if (as == NEST_SEEN && src->hidden && src->hidden[c]) as = NEST_NAMED;
            if (as == NEST_SEEN && src->using_k && src->using_k[c]) {
                vec_push(cols, star_column(a, sl, k, c, true, off));
                vec_push(&from, NULL);
                vec_push(&kind, NEST_SEEN);
                as = NEST_NAMED;
            }
            if (as == NEST_NAMED && !table) continue; /* (nothing can name it) */
            vec_push(cols, star_column(a, sl, k, c, false, off));
            vec_push(&from, table);
            vec_push(&kind, as);
        }
        if (!src->from && !src->t->auto_index && !src->t->norowid) { /* a table's rowid */
            ResultCol x = {0};
            x.e = arena_alloc(a, sizeof(Expr));
            x.e->kind = EX_COLUMN;
            x.e->off = off;
            x.e->name = "rowid";
            x.e->star = 0;
            x.e->table = src->name;
            x.text = "rowid";
            vec_push(cols, x);
            vec_push(&from, src->name);
            vec_push(&kind, NEST_ROWID);
        }
    }
    s->nest_from = arena_alloc(a, sizeof(char *) * (from.len + 1));
    s->nest_kind = arena_alloc(a, kind.len + 1);
    if (from.len) {
        memcpy(s->nest_from, from.items, sizeof(char *) * from.len);
        memcpy(s->nest_kind, kind.items, kind.len);
    }
    vec_free(&from);
    vec_free(&kind);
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
    RowSink sink = {.begin = out_sink_begin, .row = out_sink_row, .ud = out, .err = err};
    if (!run_select(db, s, &sink, err, NULL)) return false;
    out_end_rows(out);
    return true;
}

static bool select_on_rows(Db *db, Select *s, const SourceList *sl, RowSink *sink, EvalCtx *ctxp, Pins *pins);

static bool select_on(Db *db, Select *s, const SourceList *sl, RowSink *sink, EvalCtx *ctxp) {
    Pins pins = {0};
    bool ok = select_on_rows(db, s, sl, sink, ctxp, &pins);
    if (ok && sink->typed && !s->expected) {
        bool grouped = s->ngroup > 0 || s->having || s->outer_aggs;
        for (int i = 0; i < s->nres && !grouped; i++) grouped = has_aggregate(s->res[i]);
        s->expected = access_expected(ctxp, sl, s, grouped);
    }
    unpin_vectors(&pins);
    if (!ok && ctxp->err->set) return false;
    /* also when the sink stopped early (false without an error) */
    return check_unrun_select(ctxp, s) && ok;
}

static bool select_on_rows(Db *db, Select *s, const SourceList *sl, RowSink *sink, EvalCtx *ctxp, Pins *pins) {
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
        bool found = s->nested;
        if (s->nested) expand_nested(a, s, sl, rc.e->off, &cols);
        for (int k = 0; k < sl->n && !s->nested; k++) {
            const char *q = rc.e->table;
            if (q && !source_named(&sl->src[k], q)) continue;
            if (name_probe && q && name_probe->col < 0 && sl->src[k].t == name_probe->t && !ascii_casecmp_n(q, strlen(q), sl->src[k].t->name, strlen(sl->src[k].t->name))) {
                vec_push(&name_probe->places, rc.e->off);
            }
            expand_source(a, sl, k, q, rc.e->off, &cols);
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
    const bool again = s->costly_last;
    if (!again) s->where = costly_last(a, s->where);
    s->costly_last = true;
    if (!bind_scoped(s->where, &where_scope, err) || !agg_check_where(s->where, err)) return false;
    bool flat = false; /* (columns of a folded subquery show what they cost now) */
    for (int k = 0; k < sl->n; k++) flat = flat || sl->src[k].flat;
    if (flat && !again) s->where = costly_last(a, s->where);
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
        while (sink->typed && e->kind == EX_COLLATE) e = e->a;
        if (sink->typed && e->kind == EX_SUBQUERY && !check_unrun(&ctx, (Expr *)e)) return false;
        e = rcs[i].e;
        affs[i] = expr_affinity_of(e);
    }
    s->res0 = ncols > 0 ? rcs[0].e : NULL;
    const Expr **res = arena_alloc(a, sizeof(Expr *) * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) res[i] = rcs[i].e;
    s->res = res;
    s->nres = ncols;
    const char **decl = arena_alloc(a, sizeof(char *) * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) {
        const Expr *e = rcs[i].e;
        decl[i] = "";
        for (int k = 0; e->kind == EX_COLUMN && e->depth == 0 && sl && k < sl->n; k++) {
            const int c = access_level_col(sl, k, e);
            if (c >= 0 && c < sl->src[k].t->ncols && sl->src[k].t->cols[c].decl_type) decl[i] = sl->src[k].t->cols[c].decl_type;
        }
    }
    int *colls = arena_alloc(a, sizeof(int) * (size_t)(ncols + 1));
    for (int i = 0; i < ncols; i++) colls[i] = expr_own_collation(rcs[i].e);
    sink->aff = affs;
    sink->colls = colls;
    sink->decl = decl;
    bool begun = sink->begin(sink, ncols, names);
    sink->aff = NULL;
    sink->colls = NULL;
    sink->decl = NULL;
    if (!begun) return false;

    /* as SQLite: GROUP BY, HAVING or an aggregate in the result makes the
     * query aggregate; an aggregate in ORDER BY alone is a misuse */
    if (agg_in_subs(s) && !bind_unrun(&ctx)) return false;
    bool grouped = s->ngroup > 0 || s->having || s->outer_aggs;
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
        s->order_ref = ref;
        if (ok) pin_vectors(&ctx, sl, s, rcs, ncols, pins);
        if (ok && grouped) ok = select_grouped(s, sl, rcs, ncols, ref, &ctx, &wins, limit, offset, sink);
        else if (ok) ok = select_windowed(s, sl, rcs, ncols, ref, &ctx, &wins, limit, offset, sink);
        vec_free(&wins);
        return ok;
    }
    if (grouped || s->norder || s->distinct) {
        int *ref = arena_alloc(a, sizeof(int) * (size_t)(s->norder + 1));
        if (!resolve_order(s, &base, rcs, ncols, ref, err)) return false;
        s->order_ref = ref;
        pin_vectors(&ctx, sl, s, rcs, ncols, pins);
        if (grouped) return select_grouped(s, sl, rcs, ncols, ref, &ctx, &wins, limit, offset, sink);
        return select_buffered(s, sl, rcs, ncols, ref, &ctx, limit, offset, sink, false);
    }
    int64_t produced = 0;
    pin_vectors(&ctx, sl, s, rcs, ncols, pins);
    Scan sc;
    scan_init(&sc, sl, s->from, &ctx);
    if (limit >= 0 && limit < INT64_MAX - offset) sc.first_rows = limit + offset;
    sc.can_stream = no_row_kept(s, rcs, ncols);
    sc.any_order = s->any_order && limit < 0 && !offset;
    scan_narrow(&sc, s->where);
    scan_covering(&sc, s);
    s->outermost = (short)(1 + (sc.ord ? sc.ord[0] : 0));
    bool ok = true;
    EmbedRows er;
    er_init(&er, s, sl, rcs, ncols, false, &ctx);
    EmitRow em = {&ctx, rcs, ncols, row, sink};
    if (offset > 0 && (!s->where || sc.exact)) offset -= scan_skip(&sc, offset);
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
