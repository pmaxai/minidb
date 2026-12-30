/* SELECT pipeline: see exec_int.h. */
#include <stdlib.h>
#include "fts_match.h"
#include "guess.h"
#include "antijoin.h"
#include "astwalk.h"
#include "groupbest.h"
#include "mixcap.h"
#include "nearcap.h"
#include "subbest.h"
#include "select_int.h"
#include "laterows.h"
#include "unread.h"
#include "cold.h"
#include "colindex.h"
#include "func_json.h"
#include "rows.h"

#include <math.h>
#include <string.h>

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

static void er_init(EmbedRows *er, const ReadySelect *r, EvalCtx *ctx) {
    er->on = r->embeds;
    er->n = 0;
    er->width = er->on && r->sl->n > 1 ? r->sl->width : 0;
    er->copies = NULL;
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
static bool er_flush(EmbedRows *er, const Select *s, const ReadySelect *w, EvalCtx *ctx, bool (*fn)(void *), void *ud) {
    if (!er->n) return true;
    EmbedBatch eb = {0};
    for (int r = 0; r < er->n; r++) {
        ctx->row = er->row[r];
        ctx->rowid = er->rowid[r];
        for (int i = 0; i < w->ncols; i++) embed_batch_add(&eb, ctx, w->rcs[i].e);
        for (int i = 0; i < s->norder; i++) embed_batch_add(&eb, ctx, s->order[i].e);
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

/* … of one table by rank: does `rowid IN (…)` name few rows beside those that
 * the MATCH finds? Then each of them gets its rank. */
static bool among_few(Scan *sc, const Select *s, const JoinTopk *j) {
    enum { TIMES = 32 };
    const int64_t *ids;
    int n;
    return scan_rowid_list(sc, sc->sl->src[0].t, s->where, true, &ids, &n) && (size_t)n < j->rows / TIMES;
}

/* The first `most` rows of a join in the order of a distance or rank of one
 * of its tables (jointopk.c), in c: 1, or 0 if not so, -1 on an error; 2: *star
 * has them. */
static int join_topk(Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t most, Collector *c, struct Star **star) {
    const SourceList *sl = r->sl;
    ResultCol *rcs = r->rcs;
    const int ncols = r->ncols;
    int *ref = r->ref;
    JoinTopk j;
    Scan sc;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    Score one;
    const Expr *own = NULL;
    double share = 0.5;
    bool looked = false;
    if (sl->n == 1 && (e->kind == EX_COLUMN || !score_of(ctx, e, &one))) return 0;
    scan_init(&sc, sl, s->from, ctx);
    const bool late = sl->n == 1 && (one.in->kind == EX_FTS_AUX ? scan_rank_late(&sc, s->where, &own) : scan_vec_late(&sc, s->where, one.in, &own, &share));
    if (sl->n == 1 && !late && !one.n) return 0;
    if (!join_topk_plan(&j, &sc, e, &s->order[0], most) || r->embeds) return 0;
    j.fit = (size_t)most + (size_t)most / 4 + 2;
    j.exact = j.exact || c->keep;
    j.late = late;
    j.own = own;
    const bool rank = j.e->kind == EX_FTS_AUX;
    if (late) j.take = rank ? (size_t)((double)most * 1.5 / share) + 32 : (size_t)((double)most * 2 / share) + 4; /* (searches by clusters take longer for more) */
    else if (sl->n == 1) j.take = (size_t)most + 8; /* (a few may go again: jointopk.c drop_last) */
    if (sl->n > 1 ? join_topk_first(&j, s, sl, ctx, most) : rank && late && among_few(&sc, s, &j)) return 0;
    if (sl->n > 1 && !rank && !j.order.desc && !c->keep && !r->embeds && (*star = star_near(s, sl, ctx, rcs, ncols, ref, &r->wins, &j, most)) != NULL) return 2;
    for (;;) {
        bool all, ok = true;
        if (j.take > j.rows / 8 || !join_topk_round(&j, &sc, s, &all)) {
            cold_unfill(&sc); /* (with only the best rows of the round before) */
            return sc.failed ? -1 : 0;
        }
        while (ok && scan_next(&sc, &ok)) {
            bool keep = true;
            if (!sc.exact) ok = scan_where_ok(&sc, ctx, s->where, &keep);
            if (ok && keep) ok = collect_row(c);
        }
        if (!ok) return -1;
        if (all || (int64_t)c->rows.len >= most) {
            plan_note(ctx->db, "USE TEMP B-TREE FOR ORDER BY");
            return 1;
        }
        const int keep = c->keep;
        const size_t got = c->rows.len;
        collector_free(c); /* too few came through the join */
        collector_init(c, s, rcs, ncols, ref, ctx, most, 0);
        if (keep) collector_keep(c, keep - 1);
        const bool now = !looked && !j.needed && sl->n > 1 && !rank; /* (tables still in the file before) */
        looked = true;
        if ((now && join_topk_first(&j, s, sl, ctx, most)) || !join_topk_next(&j, s, most, got)) {
            cold_unfill(&sc);
            return 0;
        }
        scan_init(&sc, sl, s->from, ctx);
    }
}

/* Could rows of t that are equal in all ORDER BY terms come as an index
 * walked backwards has them (presorted_scan)? Not if a term is the rowid, nor
 * if no index begins with the first term. */
static bool ties_by_index(const Select *s, const ResultCol *rcs, const int *ref, const Table *t) {
    int first = -2;
    for (int i = 0; i < s->norder; i++) {
        const Expr *e = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e;
        const int col = e->kind == EX_COLUMN && !e->depth ? e->col : -2;
        if (col == -1 || (col >= 0 && col == t->ipk)) return false;
        if (!i) first = col;
    }
    bool walks = first == -2 && t->xindexes.len; /* (an expression's index) */
    for (size_t i = 0; i < t->keys.len; i++) walks = walks || t->keys.items[i].cols[0] == first;
    for (size_t i = 0; i < t->indexes.len; i++) walks = walks || t->indexes.items[i].cols[0] == first;
    return walks || (first >= 0 && t->xindexes.len);
}

/* Is each result column an ORDER BY term, too (order_in_result)? Then which rows of
 * the tables are read first makes no difference to a DISTINCT. */
static bool order_covers(const Select *s, const ResultCol *rcs, int ncols, const int *ref) {
    for (int k = 0; k < ncols; k++) {
        bool there = false;
        for (int i = 0; i < s->norder && !there; i++) there = ref[i] == k || same_column(s->order[i].e, rcs[k].e);
        if (!there || !looks_alike(rcs[k].e)) return false;
    }
    return true;
}

/* keep: the rows themselves are the result (collector_keep, ncols 0). */
static bool select_buffered(Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink, bool keep) {
    const SourceList *sl = r->sl;
    ResultCol *rcs = r->rcs;
    const int ncols = r->ncols;
    int *ref = r->ref;
    Collector c;
    collector_init(&c, s, rcs, ncols, ref, ctx, limit, offset);
    if (keep) collector_keep(&c, sl->n > 1 ? sl->width : 0);
    bool ok = true;
    const bool shown = !s->distinct || order_in_result(s, rcs, ncols, ref);
    const bool some = limit > 0 && limit < INT64_MAX - offset, leads = some && shown;
    if (sl->n && some) {
        struct Star *star = NULL;
        int got = s->distinct ? 0 : join_topk(s, r, ctx, limit + offset, &c, &star);
        if (star) {
            collector_free(&c);
            ReadySelect one = *r;
            one.of = star->s;
            one.sl = &star->sl;
            one.rcs = star->rcs;
            return select_buffered(star->s, &one, &star->ctx, limit, offset, sink, false);
        }
        if (!got && leads) got = lead_join(s, r, ctx, limit + offset, &c);
        if (!got && s->best_only && sl->n > 1) got = -1; /* (mixcap.c: without a search it is not wanted) */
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
            if (!s->where && !keep) sc.skip_rows = offset;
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
    sc.topk_only = s->best_only;
    sc.may_stop = limit >= 0 && !s->norder; /* (DISTINCT) */
    sc.can_cover = !keep;
    sc.can_stream = !keep && !r->embeds; /* (rows of embed() wait in batches) */
    sc.any_order = !keep && sl->n == 1; /* (only large tables stream) */
    if (sl->n == 1 && any_desc(s) && ties_by_index(s, rcs, ref, sl->src[0].t)) sc.can_stream = false;
    sc.sorts = sl->n > 1 && !keep && !r->embeds && shown && limit < INT64_MAX - offset;
    sc.resorts = sc.sorts && s->distinct && !order_covers(s, rcs, ncols, ref);
    sc.sorts_most = sc.sorts && limit >= 0 ? limit + offset : 0;
    if (s->norder) sc.sorts_by = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    if (sl->n > 1 && some && s->norder && !s->distinct && !r->embeds) scan_near_pairs(&sc, sc.sorts_by, &s->order[0], &c);
    scan_narrow(&sc, s->where);
    if (sc.topk_none) {
        collector_free(&c);
        return false;
    }
    if (sc.sqlite_ord) sc.pairs = NULL; /* (its rows are wanted all) */
    if (sc.sqlite_ord && !sc.resorts) {
        collector_free(&c);
        return join_sorted(s, r, ctx, &sc, limit, offset, sink);
    }
    if (sl->n > 1 && leads) {
        const int got = lead_scan(&sc, s, r, limit + offset, &c);
        if (got) {
            ok = got > 0 && collector_finish(&c, limit, offset, sink);
            collector_free(&c);
            return ok;
        }
        struct Star *star = s->distinct || r->embeds || keep || !star_sorts(&sc, sc.sorts_by) ? NULL : star_begin(&sc, s, rcs, ncols, ref, &r->wins);
        if (star) {
            collector_free(&c);
            ReadySelect one = *r;
            one.sl = &star->sl;
            one.rcs = star->rcs;
            return select_buffered(star->s, &one, &star->ctx, limit, offset, sink, false);
        }
    }
    offset -= sc.skipped;
    scan_covering(&sc, s);
    const int64_t most = limit > INT64_MAX - offset ? INT64_MAX : limit + offset; /* LIMIT 9223372036854775807 OFFSET 3 */
    if (limit >= 0 && !scan_rank_topk(&sc, s, rcs, ref, most)) ok = false;
    if (ok && limit >= 0 && !scan_vec_topk(&sc, s, rcs, ref, most)) ok = false;
    bool presorted = ok && limit >= 0 && presorted_index(s, sl, rcs, ref, &sc, ctx);
    if (ok && limit >= 0 && !presorted && !scan_col_topk(&sc, s, rcs, ref, most)) ok = false;
    /* DESC also without LIMIT: ties then come as from SQLite's index walk */
    presorted = presorted || (ok && (limit >= 0 || any_desc(s)) && presorted_scan(s, sl, rcs, ref, &sc, ctx));
    EmbedRows er;
    er_init(&er, r, ctx);
    bool all = false;
    const int prefix = ok && !presorted && limit > 0 && c.k && !er.on ? sorted_prefix(s, sl, rcs, ref, &sc, ctx, most, &all) : 0;
    presorted = presorted || all;
    const bool first = ok && !presorted && limit > 0 && !er.on && distinct_first(s, rcs, ncols, ref, &sc, most);
    if (ok && !presorted && !first && !prefix && limit > 0 && !er.on && s->norder && shown) {
        scan_top_keys(&sc, s->where, ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e, &s->order[0], most, s->distinct ? TOP_VALUES : s->norder > 1 ? TOP_EQUALS : TOP_ROWS);
    }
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
    const bool any = s->distinct && !s->norder && limit >= 0; /* (the first different ones will do) */
    if (ok && s->distinct && !any && !first && !presorted && !er.on) c.differ = scan_different(&sc, s, rcs, ncols);
    if (s->distinct && !s->norder && limit < 0 && !keep && !er.on) c.to = sink, c.now = arena_alloc_raw(ctx->arena, sizeof(Value) * (size_t)(ncols + 1));
    while (ok && !(any && (int64_t)c.rows.len >= most) && scan_next(&sc, &ok)) {
        bool pass = true;
        if (!sc.exact) ok = scan_where_ok(&sc, ctx, s->where, &pass);
        if (ok && pass) {
            if (kept < 0) {
                kept++;
                continue;
            }
            if (er.on) {
                er_push(&er, ctx);
                if (er.n == EMBED_ROWS) ok = er_flush(&er, s, r, ctx, collect_one, &c);
            } else {
                ok = collect_row(&c);
            }
            /* rows arrive in ORDER BY order: the first ones are the answer */
            if (presorted && limit >= 0 && ++kept >= limit) break;
            if (prefix && ok && collector_past(&c, prefix)) break;
            if (first && (int64_t)c.rows.len >= most) break;
        }
    }
    if (ok) ok = er_flush(&er, s, r, ctx, collect_one, &c);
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

/* What binding a subquery in t, a copy of s, has told of s itself. */
static void noted_back(Select *s, const Select *t) {
    s->correlated = s->correlated || t->correlated;
    s->no_memo = s->no_memo || t->no_memo;
    s->outer_aggs = s->outer_aggs || t->outer_aggs;
    s->subs = s->subs || t->subs;
    s->outer = t->outer;
    s->nouter = t->nouter;
}

bool select_first_rows(Select *s, const SourceList *sl, EvalCtx *ctx, const OrderTerm *by, int nby, int64_t k, WinRows *rows) {
    int *ref;
    Select *t = ordered_by(s, by, nby, &ref, ctx->arena);
    RowSink sink = {.row = kept_row, .ud = rows, .err = ctx->err};
    Select *was = ctx->sel; /* (the planner asks it for the order) */
    if (was == s) ctx->sel = t;
    ReadySelect r = {.of = t, .sl = sl, .ref = ref};
    ready_functions(t, &r);
    const bool ok = select_buffered(t, &r, ctx, k, 0, &sink, true);
    ctx->sel = was;
    noted_back(s, t);
    return ok;
}

void scan_to_sort(Scan *sc, Select *s, const SourceList *sl, EvalCtx *ctx, const OrderTerm *by, int nby) {
    int *ref;
    Select *t = ordered_by(s, by, nby, &ref, ctx->arena), *was = ctx->sel;
    if (was == s) ctx->sel = t;
    scan_init(sc, sl, s->from, ctx);
    sc->sorts = sc->resorts = sc->sl->n > 1;
    scan_narrow(sc, s->where);
    scan_covering(sc, t);
    if (any_desc(t)) presorted_scan(t, sl, NULL, ref, sc, ctx);
    ctx->sel = was;
    noted_back(s, t);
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

static bool can_run_again(Db *db, const Select *s, ReadySelect *r);
static bool run_again(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer);

/* The rows of VALUES, bound as they come the first time (bind); *more: the
 * sink wants all of them. */
static bool values_rows(Select *s, EvalCtx *ctx, const ReadySelect *r, RowSink *sink, bool bind, bool *more) {
    sink->aff = r->affs;
    const bool begun = sink->begin(sink, r->ncols, r->names);
    sink->aff = NULL;
    if (!begun) return false;
    Value *row = arena_alloc(ctx->arena, sizeof(Value) * (size_t)(r->ncols + 1));
    BindScope sc = {NULL, NULL, 0, ctx->parent, s};
    *more = !((const Db *)ctx->db)->dry; /* (a dry run only binds) */
    for (int k = 0; k < s->nvalues && (bind || *more); k++) {
        for (int i = 0; i < r->ncols; i++) {
            if (bind && !bind_scoped(s->values[k][i], &sc, ctx->err)) return false;
            if (*more && !eval_expr(ctx, s->values[k][i], &row[i])) return false;
        }
        if (*more) *more = sink->row(sink, row);
    }
    return true;
}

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
    static const SourceList none = {0};
    ReadySelect r = {.of = s, .sl = &none, .ncols = n, .names = names, .affs = affs};
    bool more;
    if (!values_rows(s, &ctx, &r, sink, true, &more)) return false;
    for (int k = 0; k < s->nvalues; k++) {
        for (int i = 0; i < n; i++) {
            if (!check_unrun(&ctx, s->values[k][i])) return false;
        }
    }
    if (s->nvalues) { /* SQLite: the columns' affinities are the last row's (as a compound's last core) */
        s->res0 = s->values[s->nvalues - 1][0];
        s->res = (const Expr *const *)s->values[s->nvalues - 1];
        s->nres = n;
    }
    if (can_run_again(db, s, &r)) {
        s->ready = arena_alloc(a, sizeof r);
        *s->ready = r;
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
    const uint64_t colds = db->cold_uses;
    if (!run_depth && !outer) db->memo = true; /* (a DML statement's subqueries read data that it changes) */
    run_depth++;
    bool ok = run_select_in(db, s, sink, err, outer);
    if (!ok && db->dry && err->set) s->ran = false; /* (whoever needs its rows, or checks it, says why not) */
    run_depth--;
    db->memo = memo;
    if (db->reading) cold_rest(db, colds);
    return ok;
}

static bool run_query(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    db->runs++;
    if (!db->dry && !db->plan && limit_none(s)) {
        db->rerun = NULL;
        db->dry++;
        const bool ok = run_query(db, s, sink, err, outer);
        db->dry--;
        return ok;
    }
    if (db->rerun == s) return s->compound ? compound_again(db, s, sink, err, outer) : run_again(db, s, sink, err, outer);
    if (s->compound) return run_compound(db, s, sink, err, outer);
    if (s->values) return run_values(db, s, sink, err, outer);
    EvalCtx ctx = {.arena = &db->stmt_arena, .err = err, .subquery = subquery_hook, .db = db,
                   .parent = outer, .sel = s};
    SourceList sl;
    if (!build_sources(db, s, &sl, &ctx)) return false;
    if (s->compound) return run_compound(db, s, sink, err, outer);
    ctx.scope = &sl;
    if (s->guess && !db->dry && !db->plan) return guess_run(db, s, &sl, sink, &ctx);
    return select_on(db, s, &sl, sink, &ctx);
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

/* Rows as they come: no groups, no order, no DISTINCT. */
static bool select_plain(Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink) {
    int64_t produced = 0;
    Scan sc;
    scan_init(&sc, r->sl, s->from, ctx);
    if (limit >= 0 && limit < INT64_MAX - offset) sc.first_rows = limit + offset;
    sc.may_stop = limit >= 0 || sink->few;
    sc.enough = sink->ends;
    if (r->sl->n == 1 && !s->where) sc.skip_rows = offset;
    sc.can_cover = true;
    sc.can_stream = !r->embeds; /* (rows of embed() wait in batches) */
    sc.any_order = r->sl->n == 1 && limit < 0 && !offset; /* (only large tables stream) */
    sc.sorts = r->sl->n > 1 && !r->embeds && limit < INT64_MAX - offset;
    sc.sorts_most = sc.sorts && limit >= 0 ? limit + offset : 0;
    sc.resorts = !s->any_order || limit >= 0 || offset;
    scan_narrow(&sc, s->where);
    scan_covering(&sc, s);
    s->outermost = (short)(1 + (sc.ord ? sc.ord[0] : 0));
    bool ok = true;
    EmbedRows er;
    er_init(&er, r, ctx);
    EmitRow em = {ctx, r->rcs, r->ncols, arena_alloc(ctx->arena, sizeof(Value) * (size_t)(r->ncols + 1)), sink};
    offset -= sc.skipped;
    if (offset > 0 && (!s->where || sc.exact)) offset -= scan_skip(&sc, offset);
    if (limit < 0 && offset <= 0 && !er.on && r->ncols == 1 && scan_column(&sc, r->rcs[0].e, sink)) return true;
    while (limit != 0 && scan_next(&sc, &ok)) {
        if (s->where && !sc.exact) {
            bool yes;
            if (!eval_test(ctx, s->where, false, &yes)) return false;
            if (!yes) continue;
        }
        if (offset > 0) {
            offset--;
            continue;
        }
        produced++;
        if (er.on) {
            er_push(&er, ctx);
            if (er.n == EMBED_ROWS && !er_flush(&er, s, r, ctx, emit_one, &em)) return false;
        } else if (!emit_one(&em)) {
            return false;
        }
        if (limit > 0 && produced >= limit) break;
    }
    if (ok && !er_flush(&er, s, r, ctx, emit_one, &em)) return false;
    return ok;
}

static bool ready_begin(const ReadySelect *r, RowSink *sink) {
    sink->aff = r->affs;
    sink->colls = r->colls;
    sink->decl = r->decl;
    const bool begun = sink->begin(sink, r->ncols, r->names);
    sink->aff = NULL;
    sink->colls = NULL;
    sink->decl = NULL;
    return begun;
}

static bool ready_limits(const Select *s, EvalCtx *ctx, int64_t *limit, int64_t *offset) {
    *limit = -1, *offset = 0;
    if (s->limit && !eval_limit(ctx, s->limit, limit)) return false;
    if (s->offset && !eval_limit(ctx, s->offset, offset)) return false;
    if (*offset < 0) *offset = 0;
    return true;
}

/* SELECT DISTINCT … of a join: on its large table alone, if it is a star;
 * rows of one table: with its subqueries as lookups. */
static struct Star *rows_star(Select *s, const ReadySelect *r, EvalCtx *ctx, int64_t limit) {
    if (r->grouped || r->wins.len || r->embeds || (s->norder && !r->ref)) return NULL; /* (EXISTS: its order is not asked for) */
    if (r->sl->n == 1) return limit >= 0 && !r->ref ? NULL : star_alone(s, r->sl, ctx, r->rcs, r->ncols, r->ref, &r->wins, NULL);
    if (!r->ref || !s->distinct || !star_likely(r->sl)) return NULL;
    Scan sc;
    scan_init(&sc, r->sl, s->from, ctx);
    scan_narrow(&sc, s->where);
    return star_begin(&sc, s, r->rcs, r->ncols, r->ref, &r->wins);
}

bool ready_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink) {
    struct Star *star = rows_star(s, r, ctx, limit);
    if (star) {
        ReadySelect one = *r;
        one.of = star->s;
        one.sl = &star->sl;
        one.rcs = star->rcs;
        return r->ref ? select_buffered(star->s, &one, &star->ctx, limit, offset, sink, false) : select_plain(star->s, &one, &star->ctx, limit, offset, sink);
    }
    Pins pins = {0};
    if (r->pins) pin_vectors(ctx, r->sl, s, r->rcs, r->ncols, &pins);
    const bool ok = r->grouped    ? select_grouped(s, r->sl, r->rcs, r->ncols, r->ref, ctx, &r->wins, limit, offset, sink)
                    : r->wins.len ? select_windowed(s, r->sl, r->rcs, r->ncols, r->ref, ctx, &r->wins, limit, offset, sink)
                    : r->ref      ? select_buffered(s, r, ctx, limit, offset, sink, false)
                                  : select_plain(s, r, ctx, limit, offset, sink);
    unpin_vectors(&pins);
    return ok;
}

bool select_ready(const Select *s) {
    if (!s->compound) return s->ready && s->ready->of == s;
    if (!s->correlated || s->nctes) return false;
    for (const Select *c = s->compound; c; c = c->next) {
        if (!c->part_again || c->compound || !select_ready(c)) return false;
    }
    return true;
}

/* The WITH table whose rows t has, of s or of a query that runs it as an item
 * of its FROM. */
static Cte *own_with(const Select *s, const Table *t) {
    for (; s; s = s->reader) {
        for (int i = 0; i < s->nctes; i++) {
            if (s->ctes[i].table == t) return &s->ctes[i];
        }
    }
    return NULL;
}

/* Every run after the first of a correlated subquery that reads tables in
 * memory: what the first one bound and looked up holds for all of them
 * (nothing changes while the statement runs), and what a run allocates goes
 * with it (Db.run_arena; subquery.c run_sub). */
static bool can_run_again(Db *db, const Select *s, ReadySelect *r) {
    if (r->as) {
        ReadySelect as = *r->as;
        return !s->ready && can_run_again(db, as.of, &as);
    }
    if (s->ready || !(db->memo || db->steady) || db->dry || db->plan || s->nested) return false;
    if (!s->part_again && (!s->correlated || s->next)) return false;
    if (r->sl->n > 1 && !s->plan) return false;
    for (int k = 0; k < r->sl->n; k++) {
        const Source *src = &r->sl->src[k];
        const Table *t = src->t;
        if (s->from[k].is_func && s->from[k].lateral && t != s->from[k].kept) {
            if (!table_function_refills(&s->from[k])) return false;
            r->made = true;
            continue;
        }
        if (s->from[k].sub && t != s->from[k].kept) {
            if (!s->from[k].sub->correlated || !select_ready(s->from[k].sub)) return false;
            r->made = true;
            continue;
        }
        Cte *own = t != s->from[k].kept && (t->gen || t->again) ? own_with(s, t) : NULL;
        if (own && cte_can_again(own, t)) {
            s->from[k].recurs = own;
            r->made = true;
            continue;
        }
        if (src->lateral || t->gen || table_cold(t) || t->stream || t->origin || t->partial || t->view_sql) return false;
        if (t != s->from[k].kept && !t->of_step && catalog_find(&db->catalog, t->name) != t) return false;
    }
    return true;
}

/* Item it's rows for this run: is it such an item? */
static bool made_item(const FromItem *it) { return (it->is_func && it->lateral) || (it->sub && !it->kept) || it->recurs; }

static void put_away(Table *t);

static bool as_it_is(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

/* The rows of a correlated subquery in FROM, for the current row of the
 * queries around ctx's. */
static bool subquery_again(FromItem *it, EvalCtx *ctx, Table *t) {
    Db *db = ctx->db;
    put_away(t);
    t->last_rowid = 0;
    table_touch(t);
    TableSink ts = {.db = db, .t = t};
    for (int c = 0; c < t->ncols; c++) ts.reals = ts.reals || (t->cols[c].aff == AFF_REAL && !t->cols[c].no_aff);
    RowSink sink = {.begin = as_it_is, .row = table_sink_row, .ud = &ts, .err = ctx->err, .typed = true};
    db->rerun = it->sub;
    const bool ok = run_select(db, it->sub, &sink, ctx->err, ctx->parent);
    row_bulk_end(&ts.rows);
    return ok;
}

/* What its MATCHes know is this run's (of a keyword table). */
static void forget_matches(const SourceList *sl) {
    for (int k = 0; k < sl->n; k++) {
        if (sl->src[k].t->fts) fts_match_forget(sl->src[k].match);
    }
}

static bool ready_run(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    ReadySelect *r = s->ready;
    db->rerun = NULL;
    EvalCtx ctx = {.arena = &db->run_arena, .keep = &db->stmt_arena, .err = err, .subquery = subquery_hook, .db = db,
                   .parent = outer, .sel = s, .scope = r->sl};
    bool more;
    if (s->values) return values_rows(s, &ctx, r, sink, false, &more) && more;
    for (int k = 0; k < r->sl->n && r->made; k++) {
        bool ok = true;
        FromItem *it = &s->from[k];
        if (!made_item(it) || r->sl->src[k].lateral) continue; /* (that one runs for each row: scan.c) */
        if (it->recurs) ok = cte_again(it->recurs, r->sl->src[k].t, &ctx);
        else if (it->sub) ok = subquery_again(it, &ctx, r->sl->src[k].t);
        else table_function_again(it, &ctx, r->sl->src[k].t, &ok);
        if (!ok) return false;
    }
    int64_t limit, offset;
    if (!ready_limits(s, &ctx, &limit, &offset) || !ready_begin(r, sink)) return false;
    if (r->as) {
        r = r->as;
        s = (Select *)r->of;
        ctx.sel = s;
        ctx.scope = r->sl;
    }
    return ready_rows(s, r, &ctx, limit, offset, sink);
}

static bool run_again(Db *db, Select *s, RowSink *sink, DbError *err, EvalCtx *outer) {
    forget_matches(s->ready->sl);
    const bool ok = ready_run(db, s, sink, err, outer);
    forget_matches(s->ready->sl);
    return ok;
}

static void put_away(Table *t) {
    for (size_t i = 0; t && i < t->rows.len; i++) {
        Row *r = t->rows.items[i];
        for (int c = 0; c < t->ncols; c++) {
            if (r->vals[c].type == VT_TEXT) json_unmark(r->vals[c].u.s);
        }
        row_unref(r);
    }
    if (t) t->rows.len = 0;
}

/* The rows of the first run stay until the statement ends: its result may
 * point into them. */
static void keep_first(Db *db, const Select *s) {
    for (int k = 0; k < s->nfrom; k++) {
        const FromItem *it = &s->from[k];
        if (!made_item(it)) continue;
        Table *from[2] = {s->ready->sl->src[k].t, it->past}, *stay = table_new("(rows)");
        for (int j = 0; j < 2; j++) {
            for (size_t i = 0; from[j] && i < from[j]->rows.len; i++) rows_push(stay, from[j]->rows.items[i]);
            if (from[j]) from[j]->rows.len = 0;
        }
        vec_push(&db->temps, stay);
    }
}

bool ready_makes_rows(const Select *s) {
    if (!s->compound) return s->ready->made;
    for (const Select *c = s->compound; c; c = c->next) {
        if (c->ready->made) return true;
    }
    return false;
}

void ready_put_away(const Select *s) {
    for (const Select *c = s->compound; c; c = c->next) {
        if (c->ready->made) ready_put_away(c);
    }
    for (int k = 0; k < s->nfrom; k++) {
        const FromItem *it = &s->from[k];
        if (!made_item(it)) continue;
        if (it->sub && ready_makes_rows(it->sub)) ready_put_away(it->sub);
        put_away(s->ready->sl->src[k].t);
        put_away(it->past);
    }
}

bool select_rows(Select *s, ReadySelect *r, EvalCtx *ctx, int64_t limit, int64_t offset, RowSink *sink) {
    AntiJoin *x = arena_alloc(ctx->arena, sizeof *x);
    if (anti_join(s, r, ctx, x)) {
        r->as = &x->r;
        return ready_rows(x->s, &x->r, &x->ctx, limit, offset, sink);
    }
    Pins pins = {0};
    if (r->pins) pin_vectors(ctx, r->sl, s, r->rcs, r->ncols, &pins);
    bool done;
    bool ok = best_groups(s, r, ctx, limit, offset, sink, &done);
    if (ok && !done) ok = best_by_sub(s, r, ctx, limit, offset, sink, &done);
    if (ok && !done) ok = near_capped_rows(s, r, ctx, limit, offset, sink, &done);
    if (ok && !done) ok = mixed_rows(s, r, ctx, limit, offset, sink, &done);
    if (ok && !done) ok = late_rows(s, r, ctx, limit, offset, sink, &done);
    if (ok && !done) ok = ready_rows(s, r, ctx, limit, offset, sink);
    unpin_vectors(&pins);
    return ok;
}

/* Does anything in s still name a WITH table of its own (none that was
 * folded into it)? */
static bool names_with(const Select *s) {
    Select one = *s;
    one.nctes = 0;
    one.next = NULL;
    for (int i = 0; i < s->nctes; i++) {
        if (select_reads_table(&one, s->ctes[i].name)) return true;
    }
    return false;
}

bool select_on(Db *db, Select *s, SourceList *sl, RowSink *sink, EvalCtx *ctxp) {
    EvalCtx ctx = *ctxp; /* subqueries run below point at this copy */
    ReadySelect r = {.of = s, .sl = sl};
    int64_t limit, offset;
    if (!ready_bind(s, &ctx, &r) || !ready_limits(s, &ctx, &limit, &offset) || !ready_columns(s, sink, &ctx, &r)) return false;
    if (!ready_begin(&r, sink) || !ready_kind(s, &ctx, &r)) return false;
    if (s->no_values && !ready_no_values(s, &ctx, &r)) return false;
    if (s->unread && !unread_drop(s, &ctx, &r)) return false;
    if (!access_in_line(&ctx, s, sl)) return false;
    bool ok = s->no_ties ? best_no_ties(s, &r, &ctx, limit, sink) : select_rows(s, &r, &ctx, limit, offset, sink);
    if (ok && sink->typed && !s->expected) s->expected = access_expected(ctxp, sl, s, r.grouped);
    /* (also when the sink stopped early: false without an error) */
    const bool bound = (ok || !ctxp->err->set) && check_unrun_select(ctxp, s);
    s->shown = NULL;
    if (!bound) return false;
    if (can_run_again(db, s, &r)) {
        SourceList *list = arena_alloc(ctx.arena, sizeof *list);
        *list = *sl;
        s->ready = arena_alloc(ctx.arena, sizeof r);
        *s->ready = r;
        s->ready->sl = list;
        if (s->nctes && !names_with(s)) s->nctes = 0;
        if (r.made) keep_first(db, s);
    }
    return ok;
}
