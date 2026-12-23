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
    }
    return true;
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
    if (w->kind != EX_BINARY || w->op != OP_EQ || w->coll) return false; /* (NOCASE: 'a' and 'A' pass) */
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
    if (s->distinct || s->norder == 0 || sl->n != 1 || sl->src[0].t->stream) return false;
    int *cols = arena_alloc(ctx->arena, sizeof(int) * (size_t)s->norder);
    int n = 0, ndesc = 0, nfirst = 0;
    for (int i = 0; i < s->norder; i++) {
        const Expr *e = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e;
        if (!e || e->kind != EX_COLUMN || e->depth != 0 || e->coll) return false; /* (indexes: BINARY order) */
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
    if (ndesc && !sc->narrowed && cols[0] >= 0 && cols[0] != t->ipk && colidx_of(t, cols[0])) {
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

/* Do the first rows of the index order the scan is in (a 32nd of all) hold
 * one more than so many different keys (columns c) in rows that pass w? */
static bool keys_soon(const Scan *sc, const Table *t, const Expr *w, const int *c, int n, bool desc, int64_t keys) {
    EvalCtx *ctx = sc->ctx;
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    const Row *last = NULL;
    int64_t found = 0;
    const size_t part = sc->ix_n / 32;
    for (size_t i = 0; i < part && found <= keys; i++) {
        const Row *r = t->rows.items[sc->ix[desc ? sc->ix_n - 1 - i : i]];
        Value v;
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        if (!eval_expr(ctx, w, &v)) break;
        if (value_truth(v) != 1) continue;
        bool same = last;
        for (int k = 0; same && k < n; k++) same = c[k] >= 0 && value_compare(r->vals[c[k]], last->vals[c[k]]) == 0;
        found += !same;
        last = r;
    }
    *ctx = was;
    return found > keys;
}

bool scan_first_keys(Scan *sc, const Expr *const *cols, int n, bool desc, int64_t keys, const Expr *where) {
    if (sc->sl->n != 1 || n < 1 || keys < 1 || sc->done || sc->failed || sc->covering || sc->reverse) return false;
    Table *t = sc->sl->src[0].t;
    if (t->stream || t->gen || t->origin || t->rows.len < 1024) return false;
    int *c = arena_alloc(sc->ctx->arena, sizeof(int) * (size_t)n);
    for (int i = 0; i < n; i++) {
        const Expr *e = cols[i];
        if (e->kind != EX_COLUMN || e->depth != 0 || e->coll) return false;
        c[i] = e->col;
    }
    if (sc->narrowed || c[0] < 0 || c[0] == t->ipk) {
        if (!scan_sorted_by(sc, c, n)) return false;
    } else {
        if (!scan_index_order(sc, c[0])) return false;
        if (!scan_sorted_by(sc, c, n) || (where ? !keys_soon(sc, t, where, c, n, desc, keys)
                                                : colidx_first_keys(t, c[0], desc, (size_t)keys, t->rows.len / 16) == SIZE_MAX)) {
            sc->ix = NULL; /* back to a plain scan */
            sc->ix_n = 0;
            sc->ix_key = NULL;
            sc->narrowed = false;
            sc->order_col = -1;
            return false;
        }
    }
    if (desc) scan_reverse(sc);
    return true;
}

/* SELECT DISTINCT of plain columns that ORDER BY names all of, in one
 * direction, with a LIMIT: the rows come in that order, so the first
 * different ones are the answer (scan_first_keys). */
static bool distinct_first(const Select *s, const ResultCol *rcs, int ncols, const int *ref, Scan *sc, int64_t keep) {
    if (!s->distinct || !s->norder) return false;
    const Expr **cols = arena_alloc(sc->ctx->arena, sizeof *cols * (size_t)s->norder);
    const bool desc = s->order[0].desc;
    for (int i = 0; i < s->norder; i++) {
        if (s->order[i].desc != desc || s->order[i].nulls) return false;
        cols[i] = ref[i] >= 0 ? rcs[ref[i]].e : s->order[i].e;
    }
    for (int k = 0; k < ncols; k++) {
        bool named = false;
        for (int i = 0; i < s->norder; i++) named = named || ref[i] == k || (rcs[k].e->kind == EX_COLUMN && cols[i]->kind == EX_COLUMN && cols[i]->col == rcs[k].e->col && !cols[i]->depth && !rcs[k].e->depth);
        if (!named) return false;
    }
    return scan_first_keys(sc, cols, s->norder, desc, keep, s->where);
}

/* Do the first rows of the index order on col that the scan is in (a 32nd
 * of all) hold keep rows that pass w (NULL: all do, a 16th), and their equals? */
static bool rows_soon(const Scan *sc, const Table *t, const Expr *w, int col, bool desc, int64_t keep) {
    EvalCtx *ctx = sc->ctx;
    const EvalCtx was = *ctx;
    DbError scratch = {0};
    ctx->err = &scratch;
    int64_t found = 0;
    const Row *last = NULL;
    bool soon = false;
    const size_t part = sc->ix_n / (w ? 32 : 16);
    for (size_t i = 0; i < part && !soon; i++) {
        const Row *r = t->rows.items[sc->ix[desc ? sc->ix_n - 1 - i : i]];
        if (found >= keep) {
            soon = value_compare(r->vals[col], last->vals[col]) != 0;
            continue;
        }
        Value v = v_int(1);
        ctx->row = r->vals;
        ctx->rowid = r->rowid;
        if (w && !eval_expr(ctx, w, &v)) break;
        if (value_truth(v) != 1) continue;
        found++;
        last = r;
    }
    *ctx = was;
    return soon;
}

/* How many of the first ORDER BY terms the scan's rows come sorted by, when
 * not by all of them (presorted_scan): ORDER BY day, id over an index on
 * day (0: none). With a LIMIT the scan can end once the first term has
 * gone past the rows kept. An unnarrowed scan is switched to an index on
 * the first term when its first rows are few enough. Joins: 1 when the
 * first term is the outermost table's rowid (the only term: *all). */
static int sorted_prefix(const Select *s, const SourceList *sl, const ResultCol *rcs, const int *ref, Scan *sc,
                         const EvalCtx *ctx, int64_t keep, bool *all) {
    *all = false;
    if (s->distinct || !s->norder || !sl->n) return 0;
    const bool desc = s->order[0].desc;
    int *cols = arena_alloc(ctx->arena, sizeof(int) * (size_t)s->norder), n = 0, m = 0;
    if (sl->n > 1) {
        const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
        if (e->kind != EX_COLUMN || e->depth != 0 || !scan_join_by(sc, e, desc, s->order[0].nulls ? 0 : keep)) return 0;
        *all = s->norder == 1;
        return 1;
    }
    Table *t = sl->src[0].t;
    if (t->stream || t->gen) return 0;
    for (; m < s->norder; m++) {
        const Expr *e = ref[m] >= 0 ? rcs[ref[m]].e : s->order[m].e;
        if (!e || e->kind != EX_COLUMN || e->depth != 0 || e->coll || s->order[m].desc != desc || s->order[m].nulls) break;
        if (fixed_col(s->where, e->col)) continue;
        cols[n++] = e->col;
        if (!m && !sc->narrowed && scan_index_order(sc, e->col)) {
            /* (rows are read in the index's order, all over memory: worth it for a small part) */
            if (e->col < 0 || !rows_soon(sc, t, s->where, e->col, desc, keep)) {
                sc->ix = NULL; /* back to a plain scan */
                sc->ix_n = 0;
                sc->ix_key = NULL;
                sc->narrowed = false;
                sc->order_col = -1;
                return 0;
            }
        }
        if (!scan_sorted_by(sc, cols, n)) {
            n--;
            break;
        }
    }
    if (!n) return 0; /* (nothing, or only terms WHERE fixes) */
    if (desc) scan_reverse(sc);
    return m;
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
    if (sl->n == 1 && (e->kind == EX_COLUMN || !score_of(ctx, e, &one) || !one.n)) return 0;
    scan_init(&sc, sl, s->from, ctx);
    if (!join_topk_plan(&j, &sc, e, &s->order[0], most) || !no_row_kept(s, rcs, ncols)) return 0;
    j.exact = j.exact || c->keep;
    if (sl->n == 1) j.take = (size_t)most + 8; /* (a few may go again: jointopk.c drop_last) */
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
        } else if (e->kind == EX_COLUMN && e->depth == 0 && !e->coll && !s->order[0].nulls &&
                   colidx_of(sl->src[0].t, e->col)) {
            sc.first_rows = limit + offset;
            sc.last_rows = s->order[0].desc;
            sc.order_by = e->col;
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
    if (ok && limit >= 0 && !scan_col_topk(&sc, s, rcs, ref, most)) ok = false;
    /* DESC also without LIMIT: ties then come as from SQLite's index walk */
    bool presorted = ok && (limit >= 0 || any_desc(s)) && presorted_scan(s, sl, rcs, ref, &sc, ctx);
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

/* ---- subqueries ---- */

/* Collects the values of the first `want` columns (one with want 0, which
 * takes any number of columns: EXISTS), rows one after another; stops
 * (false without an error) after max rows. */
typedef struct ListSink {
    VEC(Value) vals;
    size_t max;
    bool one_col;
    int want;     /* 0: 1 column (one_col) or any; else exactly this many (row values) */
    bool setrow;  /* UPDATE … SET (a, b) = (SELECT …): SQLite's message for a wrong count */
    uint32_t off;
} ListSink;

static bool list_begin(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    ListSink *ls = k->ud;
    if (ls->want > 0 && ncols != ls->want) {
        if (ls->setrow) return db_error(k->err, "syntax_error", ls->off, "%d columns assigned %d values", ls->want, ncols);
        return db_error(k->err, "syntax_error", ls->off, "sub-select returns %d columns - expected %d", ncols, ls->want);
    }
    if (ls->one_col && ncols != 1) {
        return db_error(k->err, "syntax_error", ls->off, "sub-select returns %d columns - expected 1", ncols);
    }
    return true;
}

static bool list_row(RowSink *k, const Value *vals) {
    ListSink *ls = k->ud;
    if (ls->want > 1) {
        for (int i = 0; i < ls->want; i++) vec_push(&ls->vals, vals[i]);
        return ls->max == 0 || ls->vals.len < ls->max * (size_t)ls->want;
    }
    vec_push(&ls->vals, vals[0]);
    return ls->max == 0 || ls->vals.len < ls->max;
}

/* Whether e reads only its own query's row (no outer column, no
 * subquery, no window). */
static bool local_only(const Expr *e) {
    if (!e) return true;
    if (e->kind == EX_COLUMN) return e->depth == 0;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win) return false;
    if (!local_only(e->a) || !local_only(e->b) || !local_only(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!local_only(e->args[i])) return false;
    }
    return true;
}

/* The AND-terms of w. */
static void and_terms(Expr *w, Expr **out, int *n, int max) {
    if (w && w->kind == EX_BINARY && w->op == OP_AND) {
        and_terms(w->a, out, n, max);
        and_terms(w->b, out, n, max);
    } else if (w && *n < max) {
        out[(*n)++] = w;
    } else if (w) {
        *n = max + 1; /* (too many) */
    }
}

/* EXISTS (SELECT … FROM t WHERE t.col = outer), col indexed: a lookup per
 * outer row, when those are few beside t's rows. The two columns compare
 * without a conversion (their affinities are alike). */
static bool exists_by_index(const EvalCtx *ctx, const Select *sub, const Expr *in, const Expr *out, int coll) {
    const FromItem *it = &sub->from[0];
    Db *db = ctx->db;
    const SourceList *outer = ctx->scope;
    if (coll || in->col < 0 || it->sub || it->is_func || it->schema || !outer || outer->n != 1) return false;
    if (in->aff != out->aff && !(in->aff >= AFF_NUMERIC && out->aff >= AFF_NUMERIC)) return false;
    for (size_t i = 0; i < db->ctes.len; i++) {
        const char *name = ((const Cte *)db->ctes.items[i])->name;
        if (ascii_casecmp_n(name, strlen(name), it->name, strlen(it->name)) == 0) return false;
    }
    Table *t = catalog_find(&db->catalog, it->name);
    if (!t || t->view_sql || t->fts || t->cold || t->stream || t->origin || in->col == t->ipk || !colidx_of(t, in->col)) return false;
    if (outer->src[0].t->rows.len >= t->rows.len / 8) return false;
    colidx_build_now(t, in->col);
    const uint32_t *pos;
    size_t n;
    return colidx_equal(t, in->col, v_int(0), ctx->arena, &pos, &n);
}

/* EXISTS (SELECT … FROM one source WHERE inner = outer AND rest), the
 * outer side a column of the query one level up and rest local: the
 * inner values of the rows that pass rest, found once (a query of their
 * own), go into a hash set, and each outer row is a probe instead of a
 * query (SQLite: a bloom filter and an automatic index). Sets
 * sub->xstate; false when it does not apply or the values are not to be
 * had (the query is then run per row as before). */
static bool exists_plan(EvalCtx *ctx, Select *sub, uint32_t off) {
    if (sub->compound || sub->next || sub->nfrom != 1 || sub->ngroup || sub->having || sub->nwin || sub->limit ||
        sub->offset || sub->nctes || !sub->where) {
        return false;
    }
    for (int i = 0; i < sub->ncols; i++) {
        if (!sub->cols[i].e || has_aggregate(sub->cols[i].e)) return false; /* (one row whatever WHERE says) */
    }
    enum { MAXT = 16 };
    Expr *t[MAXT];
    int nt = 0, eq = -1;
    and_terms(sub->where, t, &nt, MAXT);
    if (nt > MAXT) return false;
    const Expr *in = NULL, *out = NULL;
    for (int i = 0; i < nt; i++) {
        if (local_only(t[i])) continue;
        const Expr *a = t[i]->a, *b = t[i]->b;
        if (eq >= 0 || t[i]->kind != EX_BINARY || t[i]->op != OP_EQ || !a || !b || a->kind != EX_COLUMN ||
            b->kind != EX_COLUMN) {
            return false;
        }
        if (a->depth == 0 && b->depth == 1) in = a, out = b;
        else if (a->depth == 1 && b->depth == 0) in = b, out = a;
        else return false;
        eq = i;
    }
    if (eq < 0) return false;
    if (nt == 1 && exists_by_index(ctx, sub, in, out, t[eq]->coll)) {
        sub->xouter = out;
        sub->xinner = in;
        sub->xset = NULL;
        return true;
    }
    Expr *rest = NULL; /* the other terms, as an AND chain */
    for (int i = 0; i < nt; i++) {
        if (i == eq) continue;
        if (!rest) {
            rest = t[i];
            continue;
        }
        Expr *and = arena_alloc(ctx->arena, sizeof *and);
        and->kind = EX_BINARY;
        and->op = OP_AND;
        and->a = rest;
        and->b = t[i];
        and->off = t[i]->off;
        rest = and;
    }
    Select *d = arena_alloc(ctx->arena, sizeof *d);
    *d = *sub;
    d->cols = arena_alloc(ctx->arena, sizeof *d->cols);
    d->cols[0] = (ResultCol){(Expr *)in, NULL, "k"};
    d->ncols = 1;
    d->distinct = false;
    d->order = NULL;
    d->norder = 0;
    d->where = rest;
    d->correlated = d->cached = d->ran = false;
    d->res0 = NULL;
    d->res = NULL;
    d->nres = 0;
    d->cache = NULL;
    d->ncache = 0;
    d->xstate = -1;
    ListSink ls = {.max = 0, .one_col = true, .off = off};
    DbError scratch = {0};
    RowSink sink = {.begin = list_begin, .row = list_row, .ud = &ls, .err = &scratch};
    bool ok = run_select(ctx->db, d, &sink, &scratch, ctx) && !d->correlated;
    Expr o = *out;
    o.depth = 0; /* (this context's own column) */
    if (ok) {
        sub->xouter = out;
        sub->xinner = in;
        sub->xcoll = t[eq]->coll;
        sub->xset = in_set_new(ctx, &o, in, ls.vals.items, ls.vals.len, sub->xcoll);
    }
    vec_free(&ls.vals);
    return ok;
}

static bool exists_by_set(EvalCtx *ctx, const Expr *e, const Value **vals, size_t *n) {
    static const Value one = {.type = VT_INT, .u.i = 1};
    Select *sub = e->sub;
    if (!sub->xstate) sub->xstate = exists_plan(ctx, sub, e->off) ? 1 : -1;
    if (sub->xstate < 0) return false;
    Expr o = *sub->xouter;
    o.depth = 0;
    Value v;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, &o, &v);
    ctx->err = saved;
    if (!ok) return false;
    *vals = &one;
    if (!sub->xset) { /* (exists_by_index) */
        Table *t = v.type == VT_NULL ? NULL : catalog_find(&((Db *)ctx->db)->catalog, sub->from[0].name);
        const uint32_t *pos;
        *n = 0;
        if (t && !colidx_equal(t, sub->xinner->col, v, ctx->arena, &pos, n)) return false;
        return true;
    }
    *n = v.type != VT_NULL && in_set_has(ctx, sub->xset, &o, sub->xinner, v, sub->xcoll);
    return true;
}

/* SubqueryFn for eval: runs e->sub with ctx as the enclosing query.
 * Uncorrelated results are computed once per statement. */
static bool subquery_hook(EvalCtx *ctx, const Expr *e, size_t max, const Value **vals, size_t *n) {
    Select *sub = e->sub;
    /* (from the second row on: the first run bound it, and told whether it is correlated) */
    if (e->kind == EX_EXISTS && sub->ran && sub->correlated && sub->xstate >= 0 && !((Db *)ctx->db)->dry &&
        exists_by_set(ctx, e, vals, n)) {
        return true;
    }
    if (sub->cached) {
        *vals = sub->cache;
        *n = sub->ncache;
        return true;
    }
    if (sub->ran && memo_find(ctx, sub, vals, n)) return true;
    /* row values: a row subquery's or `(a, b) IN (SELECT …)`'s columns, rows one after another */
    const int want = e->kind == EX_EXISTS ? 0 : e->rown;
    ListSink ls = {.max = max, .one_col = e->kind != EX_EXISTS && want == 0, .want = want, .setrow = e->setrow, .off = e->off};
    RowSink sink = {.begin = list_begin, .row = list_row, .ud = &ls, .err = ctx->err, .one = e->kind == EX_SUBQUERY};
    bool ok = run_select(ctx->db, sub, &sink, ctx->err, ctx);
    if (!ok && ctx->err->set) {
        vec_free(&ls.vals);
        return false;
    }
    Value *copy = arena_alloc_raw(ctx->arena, sizeof(Value) * (ls.vals.len + 1));
    if (ls.vals.len) memcpy(copy, ls.vals.items, sizeof(Value) * ls.vals.len);
    *vals = copy;
    *n = want > 1 ? ls.vals.len / (size_t)want : ls.vals.len;
    if (e->kind == EX_IN && (sub->nvalues || sub->compound)) in_values_affinity(ctx, e, copy, *n);
    vec_free(&ls.vals);
    if (!sub->correlated && !((Db *)ctx->db)->dry) {
        sub->cached = true;
        sub->cache = copy;
        sub->ncache = *n;
    }
    memo_keep(ctx, sub, copy, *n);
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
        if (!src->from && !src->t->auto_index) { /* a table's rowid */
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
    if (e->kind == EX_BINARY && e->op == OP_AND && !e->joined && (is_false_literal(e->a) || is_false_literal(e->b))) return true;
    if (e->sub && !e->sub->ran) {
        Db *db = ctx->db;
        const int want = e->kind == EX_EXISTS ? 0 : e->rown;
        ListSink ls = {.max = 1, .one_col = e->kind != EX_EXISTS && want == 0, .want = want, .setrow = e->setrow, .off = e->off};
        RowSink sink = {.begin = list_begin, .row = list_row, .ud = &ls, .err = ctx->err};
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
    if (!s->subs) return true;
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

bool bind_unrun(EvalCtx *ctx) { return !ctx->sel || check_unrun_select(ctx, ctx->sel); }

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
        if (ok) pin_vectors(&ctx, sl, s, rcs, ncols, pins);
        if (ok && grouped) ok = select_grouped(s, sl, rcs, ncols, ref, &ctx, &wins, limit, offset, sink);
        else if (ok) ok = select_windowed(s, sl, rcs, ncols, ref, &ctx, &wins, limit, offset, sink);
        vec_free(&wins);
        return ok;
    }
    if (grouped || s->norder || s->distinct) {
        int *ref = arena_alloc(a, sizeof(int) * (size_t)(s->norder + 1));
        if (!resolve_order(s, &base, rcs, ncols, ref, err)) return false;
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
    scan_narrow(&sc, s->where);
    scan_covering(&sc, s);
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
