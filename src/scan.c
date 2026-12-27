/* FROM lists: building the sources and iterating over joined rows
 * (nested loops). See exec_int.h. */
#include "astwalk.h"
#include "cold.h"
#include "cold_write.h"
#include "colcache.h"
#include "colindex.h"
#include "fts_index.h"
#include "fts_match.h"
#include "fts_query.h"
#include "exec_int.h"
#include "labels.h"
#include "rowidset.h"
#include "rows.h"
#include "pipeline.h"
#include "pragma.h"
#include "hub.h"
#include "store.h"
#include "model.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/* FROM (SELECT …) and WITH tables: the result becomes a temporary table. */
bool table_sink_begin(RowSink *k, int ncols, const char *const *names) {
    TableSink *ts = k->ud;
    if (ts->cte && ts->cte->cols && ts->cte->ncols != ncols) {
        return db_error(k->err, "syntax_error", ERR_AT_STATEMENT, "table %s has %d values for %d columns", ts->cte->name,
                        ncols, ts->cte->ncols);
    }
    ts->t = table_new(ts->cte ? ts->cte->name : "(subquery)");
    ts->t->auto_index = true;
    vec_push(&ts->db->temps, ts->t);
    for (int i = 0; i < ncols; i++) {
        const char *name = ts->cte && ts->cte->cols ? ts->cte->cols[i] : names[i];
        if (!ts->same_names && !(ts->cte && ts->cte->cols)) name = unique_column_name(ts->t, name, &ts->db->stmt_arena);
        table_add_column(ts->t, name, "");
        /* SQLite: a result column compares with its expression's affinity */
        if (k->aff && k->aff[i] < 0) ts->t->cols[i].no_aff = true;
        else if (k->aff) ts->t->cols[i].aff = (Affinity)k->aff[i];
        if (k->colls && k->colls[i] > 0) ts->t->cols[i].coll = k->colls[i];
        ts->reals |= k->aff && k->aff[i] == AFF_REAL;
    }
    return true;
}

const Value *as_reals(const Table *t, const Value *vals, Value **buf, Arena *a) {
    Value *v = NULL;
    for (int c = 0; c < t->ncols; c++) {
        if (t->cols[c].aff != AFF_REAL || t->cols[c].no_aff || vals[c].type != VT_INT) continue;
        if (!*buf) *buf = arena_alloc_raw(a, sizeof *v * (size_t)t->ncols);
        if (!v) v = memcpy(*buf, vals, sizeof *v * (size_t)t->ncols);
        v[c] = v_real((double)vals[c].u.i);
    }
    return v ? v : vals;
}

bool table_sink_row(RowSink *k, const Value *vals) {
    TableSink *ts = k->ud;
    if (ts->reals) vals = as_reals(ts->t, vals, &ts->as_reals, &ts->db->stmt_arena);
    table_insert_bulk(&ts->rows, ts->t, vals, ts->t->last_rowid + 1);
    return true;
}

static bool same_text(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

static Table *cte_table(Db *db, Cte *c, const FromItem *it, EvalCtx *ctx, bool lazy) {
    if (c->working) return c->working;
    if (c->table && c->table->gen) { /* read again: the rows the first reader has not asked for yet too */
        bool ok = true;
        while (cte_gen_more(c->table, &ok)) {
        }
        if (!ok) return NULL;
    }
    if (c->table && !(db->changing && item_reads_changing(db, ctx->sel, it))) return c->table;
    Select *w = c->sel;
    if (c->busy) {
        db_error(ctx->err, "syntax_error", ERR_AT_STATEMENT, "circular reference: %s", c->name);
        return NULL;
    }
    c->busy = true;
    Table *t;
    CtesHidden hidden = ctes_hide(db, c->scope);
    if (cte_is_recursive(c)) {
        t = cte_recursive(db, c, ctx, lazy && !db->dry && !db->plan);
    } else {
        if (c->reads == 1 && !c->stored) {
            push_into(ctx, it, w, c->cols, c->cols ? c->ncols : 0);
            fold_idle_order(ctx->sel, w);
        }
        TableSink ts = {.db = db, .cte = c};
        RowSink sink = {.begin = table_sink_begin, .row = table_sink_row, .ud = &ts, .err = ctx->err, .typed = true};
        t = run_select(db, w, &sink, ctx->err, (EvalCtx *)c->outer) ? ts.t : NULL;
        row_bulk_end(&ts.rows);
        if (t) t->expected = w->expected;
    }
    ctes_show(db, hidden);
    c->busy = false;
    if (!db->dry) c->table = t; /* a dry run's empty result is not the CTE's */
    return t;
}

static Table *cte_open(Db *db, Cte *c, const FromItem *it, EvalCtx *ctx, bool lazy) {
    Table *t = cte_table(db, c, it, ctx, lazy);
    if (cte_correlated(c)) cte_reader_correlated(c, ctx);
    return t;
}

bool has_window(const Expr *e) {
    if (!e) return false;
    if (e->kind == EX_FUNC && e->win) return true;
    if (has_window(e->a) || has_window(e->b) || has_window(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (has_window(e->args[i])) return true;
    }
    return false;
}

/* Whether s reads its only source it once, row by row, and may stop
 * early: one FROM item, LIMIT, no ORDER BY, GROUP BY, HAVING, DISTINCT,
 * aggregates or window functions (a recursive CTE there makes its rows
 * as the scan asks, so the outer LIMIT ends its recursion, as SQLite). */
static bool streams_alone(const Select *s, const FromItem *it) {
    if (!s || s->nfrom != 1 || &s->from[0] != it || !s->limit || s->compound || s->values || s->distinct ||
        s->ngroup || s->having || s->norder) {
        return false;
    }
    for (int i = 0; i < s->ncols; i++) {
        if (agg_find(s->cols[i].e) || has_window(s->cols[i].e)) return false;
    }
    return true;
}

bool view_run(Db *db, Select *s, Table **out, DbError *err) {
    TableSink ts = {.db = db};
    RowSink sink = {.begin = table_sink_begin, .row = table_sink_row, .ud = &ts, .err = err, .typed = true};
    CtesHidden hidden = ctes_hide(db, 0); /* (a view sees no enclosing query and none of its WITH tables) */
    const bool ok = run_select(db, s, &sink, err, NULL);
    row_bulk_end(&ts.rows);
    ctes_show(db, hidden);
    if (!ok) return false;
    *out = ts.t;
    if (ts.t) ts.t->expected = s->expected, ts.t->unsteady = s->no_memo;
    return ts.t != NULL;
}

static Table *open_source(Db *db, FromItem *it, EvalCtx *ctx) {
    if (it->sub) {
        push_into(ctx, it, it->sub, it->names ? it->names->cols : NULL, it->names ? it->names->ncols : 0);
        fold_idle_order(ctx->sel, it->sub);
        TableSink ts = {.db = db, .cte = it->names, .same_names = it->sub->nested};
        RowSink sink = {.begin = table_sink_begin, .row = table_sink_row, .ud = &ts, .err = ctx->err, .typed = true};
        /* a FROM subquery sees the enclosing queries, not its siblings */
        const bool ok = run_select(db, it->sub, &sink, ctx->err, ctx->parent);
        row_bulk_end(&ts.rows);
        if (ts.t) ts.t->expected = it->sub->expected;
        if (it->sub->no_memo) outer_unsteady(ctx);
        if (it->sub->correlated && ctx->sel) { /* (and so does this query, through it) */
            ctx->sel->correlated = true;
            outer_merge(ctx->sel, it->sub, ctx->arena);
        }
        return ok ? ts.t : NULL;
    }
    if (it->is_func) {
        Table *t = table_function(it, ctx);
        if (t) vec_push(&db->temps, t);
        return t;
    }
    if (it->schema && schema_mismatch(catalog_find(&db->catalog, it->name), it->schema)) {
        table_not_there(db, it->schema, it->name, it->off, ctx->err);
        return NULL;
    }
    for (size_t i = it->schema || it->real ? 0 : db->ctes.len; i-- > 0;) { /* (main.x / temp.x is never a CTE) */
        Cte *c = db->ctes.items[i];
        if (ascii_casecmp_n(c->name, strlen(c->name), it->name, strlen(it->name)) == 0) {
            return cte_open(db, c, it, ctx, streams_alone(ctx->sel, it));
        }
    }
    Table *cold = catalog_find(&db->catalog, it->name);
    if (cold && cold->temp && it->stored) {
        table_not_there(db, 's', it->name, it->off, ctx->err);
        return NULL;
    }
    const bool names = cold && table_cold(cold) && db->dry && !cold->view_sql; /* (what the query's names mean needs no rows) */
    if (cold && cold->origin && !names) return cold_write_source(db, cold, ctx->err);
    /* (one that a transaction keeps: the rows that WHERE names, or all) */
    const bool whole = cold && cold->part && !(ctx->sel && ctx->sel->nfrom == 1 && ctx->sel->where && !cold->fts);
    if (cold && !names && !whole && (cold = cold_source(db, cold)) != NULL) return cold;
    Table *t = names ? cold : db_table(db, it->name);
    if (name_probe && t == name_probe->t && name_probe->col < 0) vec_push(&name_probe->places, it->off | PLACE_FROM);
    if (t && t->view_sql) return view_open(db, t, it, ctx);
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_methods", 14) == 0) {
        t = methods_table();
        vec_push(&db->temps, t);
    }
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_models", 13) == 0) {
        t = models_table();
        vec_push(&db->temps, t);
    }
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_branches", 15) == 0) {
        if (db_serial_only(db, ctx->err, it->off)) return NULL; /* (the main session's list) */
        t = branches_table(db);
        vec_push(&db->temps, t);
    }
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_sessions", 15) == 0) {
        if (db_serial_only(db, ctx->err, it->off)) return NULL;
        t = hub_sessions_table(db);
        vec_push(&db->temps, t);
    }
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_schema", 13) == 0) {
        t = schema_table(db, false, false);
        vec_push(&db->temps, t);
    }
    if (!t && (same_text(it->name, "sqlite_schema") || same_text(it->name, "sqlite_master"))) {
        t = schema_table(db, true, it->schema == 't');
        vec_push(&db->temps, t);
    }
    if (!t && it->schema != 'm' && (same_text(it->name, "sqlite_temp_schema") || same_text(it->name, "sqlite_temp_master"))) {
        t = schema_table(db, true, true);
        vec_push(&db->temps, t);
    }
    if (!t && pragma_list_alone(pragma_kind_of(it->name))) { /* pragma_table_list without () */
        if (!(t = table_function(it, ctx))) return NULL;
        vec_push(&db->temps, t);
    }
    if (!t && strlen(it->name) == 15 && ascii_casecmp_n(it->name, 15, "sqlite_sequence", 15) == 0) {
        t = sequence_table(db, it->schema);
        if (t) vec_push(&db->temps, t);
    }
    if (!t) {
        table_not_there(db, it->schema, it->name, it->off, ctx->err);
    }
    if (t && it->indexed_by && *it->indexed_by && !index_name_used(db, it->indexed_by)) {
        db_error(ctx->err, "syntax_error", it->indexed_by_off, "no such index: %s", it->indexed_by);
        return NULL;
    }
    return t;
}

void table_list_hint(Db *db, DbError *err, const char *want) {
    NameHint h;
    name_hint_init(&h, want);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const char *name = ((const Table *)e->value)->name;
        if (!is_hidden_name(name)) name_hint_add(&h, name);
    }
    for (size_t i = 0; i < db->ctes.len; i++) name_hint_add(&h, ((const Cte *)db->ctes.items[i])->name);
    name_hint_add(&h, "minidb_methods");
    name_hint_add(&h, "minidb_models");
    name_hint_add(&h, "minidb_schema");
    name_hint_add(&h, "minidb_branches");
    name_hint_set(&h, err, "tables");
}

static Expr *column_ref(Arena *a, const SourceList *sl, int k, int c, uint32_t off) {
    Expr *e = arena_alloc(a, sizeof(Expr));
    e->kind = EX_COLUMN;
    e->off = off;
    e->name = sl->src[k].t->cols[c].name;
    e->col = sl->src[k].base + c;
    e->aff = col_cmp_aff(sl->src[k].t, c);
    e->coll = sl->src[k].t->cols[c].coll;
    if (sl->src[k].used && c != sl->src[k].t->ipk) sl->src[k].used[c] = true;
    return e;
}

/* JOIN … USING (cols) → ON left.col = right.col AND …; the right columns
 * are hidden from * and from unqualified names. */
/* NATURAL JOIN: the right table's columns that a visible column of an
 * earlier table also has, as a USING list. */
static void natural_using(Arena *a, const SourceList *sl, FromItem *it, int k) {
    const Table *r = sl->src[k].t;
    it->using_cols = arena_alloc(a, sizeof(char *) * (size_t)(r->ncols + 1));
    it->using_offs = arena_alloc(a, sizeof(uint32_t) * (size_t)(r->ncols + 1));
    for (int c = 0; c < r->ncols; c++) {
        bool common = false;
        if (sl->src[k].hidden && sl->src[k].hidden[c]) continue;
        for (int u = 0; u < it->nusing && !common; u++) common = same_text(it->using_cols[u], r->cols[c].name);
        if (common) continue; /* (a bracketed join's second column of the name) */
        for (int j = 0; j < k && !common; j++) common = source_column(&sl->src[j], NULL, r->cols[c].name, 0) >= 0;
        if (!common) continue;
        it->using_cols[it->nusing] = r->cols[c].name;
        it->using_offs[it->nusing++] = it->off;
    }
}

static bool apply_using(Arena *a, SourceList *sl, FromItem *items, int k, DbError *err) {
    FromItem *it = &items[k];
    Source *r = &sl->src[k];
    bool build = it->on == NULL; /* a re-run subquery keeps its ON from the first run */
    for (int u = 0; u < it->nusing; u++) {
        const char *name = it->using_cols[u];
        int rc = r->from ? source_column(r, NULL, name, 0) : table_find_column(r->t, name);
        int lk = -1, lc = -1;
        for (int j = 0; j < k && lk < 0; j++) {
            int c = source_column(&sl->src[j], NULL, name, 0);
            if (c >= 0) {
                lk = j;
                lc = c;
            }
        }
        if (rc < 0 || lk < 0) {
            return db_error(err, "no_such_column", it->using_offs[u],
                            "cannot join using column %s - column not present in both tables", name);
        }
        if (!r->hidden) r->hidden = arena_alloc(a, sizeof(bool) * (size_t)(r->t->ncols + 1));
        r->hidden[rc] = true;
        if (r->from && !r->merged) r->merged = arena_alloc(a, sizeof(bool) * (size_t)(r->t->ncols + 1));
        for (int c = rc; r->from && it->join != JOIN_RIGHT && it->join != JOIN_FULL && (c = source_column(r, NULL, name, c + 1)) >= 0;) r->merged[c] = true;
        if (it->join == JOIN_RIGHT || it->join == JOIN_FULL) {
            Source *l = &sl->src[lk];
            if (!l->using_k) {
                l->using_k = arena_alloc(a, sizeof(int) * (size_t)(l->t->ncols + 1));
                l->using_c = arena_alloc(a, sizeof(int) * (size_t)(l->t->ncols + 1));
            }
            l->using_k[lc] = k + 1;
            l->using_c[lc] = rc;
            l->a = a;
        }
        if (!build) continue;
        Expr *eq = arena_alloc(a, sizeof(Expr));
        eq->kind = EX_BINARY;
        eq->op = OP_EQ;
        eq->off = it->using_offs[u];
        eq->a = column_ref(a, sl, lk, lc, eq->off);
        eq->b = column_ref(a, sl, k, rc, eq->off);
        eq->coll = eq->a->coll;
        if (it->on) {
            Expr *and = arena_alloc(a, sizeof(Expr));
            and->kind = EX_BINARY;
            and->op = OP_AND;
            and->off = eq->off;
            and->a = it->on;
            and->b = eq;
            it->on = and;
        } else {
            it->on = eq;
        }
    }
    return true;
}

static Expr *and_expr(Arena *a, Expr *l, Expr *r) {
    if (!l) return r;
    Expr *e = arena_alloc(a, sizeof *e);
    e->kind = EX_BINARY;
    e->op = OP_AND;
    e->a = l;
    e->b = r;
    e->off = l->off;
    e->end = r->end;
    return e;
}

/* t('query') on an fts5 table t (no CTE of that name) is t with
 * `t MATCH 'query'` added to the WHERE, or to the ON of a LEFT JOIN, as
 * SQLite's table-valued form; t() is t. Rewrites the tree once (is_func
 * is cleared), so a re-run subquery keeps the condition. */
static bool fts_table_call(Db *db, Select *s, int k, EvalCtx *ctx) {
    FromItem *it = &s->from[k];
    if (!it->is_func) return true;
    for (size_t i = 0; i < db->ctes.len; i++) {
        const Cte *c = db->ctes.items[i];
        if (ascii_casecmp_n(c->name, strlen(c->name), it->name, strlen(it->name)) == 0) return true;
    }
    Table *t = db_table(db, it->name);
    if (!t || !t->fts) return true;
    bool left = k > 0 && it->join == JOIN_LEFT;
    if (it->nargs > 2 || (left && it->nargs && (it->nusing || it->natural))) {
        db_error(ctx->err, it->nargs > 2 ? "wrong_argument_count" : "syntax_error", it->off,
                 it->nargs > 2 ? "too many arguments to fts5 table %s()" : "%s('query') in a LEFT JOIN with USING or NATURAL",
                 it->name);
        if (it->nargs > 2) db_error_hint(ctx->err, "%s('query') takes the MATCH query, and a rank function: 'bm25(10.0, 5.0)'", it->name);
        else db_error_hint(ctx->err, "write LEFT JOIN %s ON … AND %s MATCH 'query'", it->name, it->name);
        return false;
    }
    it->is_func = false;
    if (!it->nargs) return true;
    const char *src = it->alias ? it->alias : t->name;
    Expr *l = arena_alloc(ctx->arena, sizeof *l);
    l->kind = EX_COLUMN;
    l->name = src;
    l->table = src;
    l->off = l->end = it->off;
    Expr *m = arena_alloc(ctx->arena, sizeof *m);
    m->kind = EX_MATCH;
    m->a = l;
    m->b = it->args[0];
    m->off = it->args[0]->off;
    m->end = it->args[0]->end;
    if (left) it->on = and_expr(ctx->arena, it->on, m);
    else s->where = and_expr(ctx->arena, s->where, m);
    return true;
}

/* Do a table function's arguments name columns of the items before it?
 * Then they are bound to those (it->lateral) and the function runs per
 * row (scan.c level_start). */
static int lateral_args(Db *db, Select *s, FromItem *it, SourceList *sl, int k, EvalCtx *ctx) {
    (void)db;
    DbError scratch = {0};
    bool free_args = true;
    for (int i = 0; i < it->nargs && free_args; i++) {
        if (!bind_expr(it->args[i], NULL, &scratch)) free_args = false;
    }
    if (free_args) return 0;
    /* the items before it, then the enclosing queries (a correlated
     * subquery runs again for each outer row) */
    SourceList before = *sl;
    before.n = k;
    BindScope scope = {&before, NULL, 0, ctx->parent, s};
    for (int i = 0; i < it->nargs; i++) {
        if (!bind_scoped(it->args[i], &scope, ctx->err)) return -1;
    }
    it->lateral = true;
    return 1;
}

/* Will item it, which was read into t, be the same when its query runs again
 * within the statement? As SQLite: views, WITH tables and subqueries that
 * depend on no row are made once (but for random() and the like). */
static bool same_again(Db *db, const FromItem *it, const Table *t, const EvalCtx *ctx) {
    if (db->dry || t->gen || (db->changing && item_reads_changing(db, ctx->sel, it))) return false;
    if (it->sub) {
        if (it->sub->correlated || it->sub->no_memo) return false;
        for (size_t i = 0; i < db->ctes.len; i++) { /* (a recursion's rows of this step) */
            const Cte *c = db->ctes.items[i];
            if (c->working && select_reads_table(it->sub, c->name)) return false;
        }
        return true;
    }
    if (it->is_func) {
        bool fixed = !it->lateral;
        for (int i = 0; i < it->nargs; i++) fixed = fixed && it->args[i]->konst;
        return fixed;
    }
    for (size_t i = 0; i < db->ctes.len; i++) {
        const Cte *c = db->ctes.items[i];
        if (c->table == t) return !cte_correlated(c);
        if (c->working == t) return false;
    }
    const Table *v = it->schema || !it->name ? NULL : catalog_find(&db->catalog, it->name);
    return v && v != t && v->view_sql && !t->unsteady;
}

/* The table that item it of a query stands for. */
static Table *open_item(Db *db, FromItem *it, EvalCtx *ctx) {
    if (it->kept && !db->dry) return it->kept;
    Table *t = open_source(db, it, ctx);
    if (t && same_again(db, it, t, ctx)) it->kept = t;
    return t;
}

static bool open_sources(Db *db, Select *s, SourceList *sl, EvalCtx *ctx) {
    Arena *a = ctx->arena;
    sl->n = s->nfrom;
    sl->src = arena_alloc(a, sizeof(Source) * (size_t)(s->nfrom + 1));
    for (int k = 0; k < s->nfrom; k++) {
        FromItem *it = &s->from[k];
        if (!fts_table_call(db, s, k, ctx)) return false;
        if (it->is_func && !it->lateral && lateral_args(db, s, it, sl, k, ctx) < 0) return false;
        if (k > 0 && it->lateral) {
            /* json_each(t.col): run again for each row of the items before */
            Table *t = table_function_shape(it);
            if (!t) return no_table_function(it, ctx->err);
            vec_push(&db->temps, t);
            sl->src[k].t = t;
            sl->src[k].lateral = it;
            if (!it->used) it->used = arena_alloc(a, sizeof(bool) * (size_t)(t->ncols + 1));
            sl->src[k].used = it->used;
            sl->src[k].name = it->alias ? it->alias : t->name;
            sl->src[k].base = sl->width;
            sl->width += t->ncols + 1;
            continue;
        }
        Table *t = open_item(db, it, ctx);
        if (!t) return false;
        if (t->fts && it->nargs == 2 && !it->rank_w && !fts_rank_set(ctx, it, &(Source){.t = t}, it->args[1])) return false;
        sl->src[k].rank_w = it->rank_w;
        if (!it->used) it->used = arena_alloc(a, sizeof(bool) * (size_t)(t->ncols + 1));
        sl->src[k].used = it->used;
        sl->src[k].flat = it->flat;
        sl->src[k].indexed_by = it->indexed_by;
        sl->src[k].part = it->part;
        sl->src[k].t = t;
        sl->src[k].name = it->alias ? it->alias : t->name;
        if (it->sub && !it->alias) sl->src[k].name = "";
        if (it->sub && it->sub->nested) {
            sl->src[k].from = it->sub->nest_from;
            sl->src[k].kind = it->sub->nest_kind;
            sl->src[k].hidden = arena_alloc(a, sizeof(bool) * (size_t)(t->ncols + 1));
            for (int c = 0; c < t->ncols; c++) sl->src[k].hidden[c] = it->sub->nest_kind[c] != NEST_SEEN;
            if (it->alias) { /* (a JOIN b) AS x: what * shows is x's */
                const char **from = arena_alloc(a, sizeof(char *) * (size_t)(t->ncols + 1));
                for (int c = 0; c < t->ncols; c++) from[c] = sl->src[k].hidden[c] ? NULL : it->alias;
                sl->src[k].from = from;
            }
        }
        sl->src[k].base = sl->width;
        sl->width += t->ncols + 1;
    }
    return true;
}

bool build_sources(Db *db, Select *s, SourceList *sl, EvalCtx *ctx) {
    Arena *a = ctx->arena;
    memset(sl, 0, sizeof *sl);
    fold_from(db, s, a, ctx->parent);
    if (s->compound) return true; /* (fold_union.c) */
    const bool dry = no_rows(db, s);
    db->dry += dry;
    const bool ok = open_sources(db, s, sl, ctx);
    db->dry -= dry;
    if (!ok) return false;
    for (int k = 0; k < sl->n; k++) {
        if (sl->src[k].t->fts && !fts_rank_terms(ctx, s, sl, &s->where)) return false;
        if (sl->src[k].t->fts) break;
    }
    /* USING columns refer to earlier sources, so wide offsets must exist;
     * with one source there is no join to apply. */
    for (int k = 1; k < s->nfrom; k++) {
        if (s->from[k].natural && !s->from[k].nusing && !s->from[k].on) natural_using(a, sl, &s->from[k], k);
        if (s->from[k].nusing && !apply_using(a, sl, s->from, k, ctx->err)) return false;
        if (s->from[k].nusing) continue; /* ON built from USING is bound */
        const BindScope scope = {sl, NULL, 0, ctx->parent, s};
        if (!bind_scoped(s->from[k].on, &scope, ctx->err) || !agg_check_where(s, s->from[k].on, ctx->err)) return false;
        EvalCtx in = *ctx;
        in.sel = s;
        in.scope = sl;
        if (!where_fix(&in, &s->from[k].on)) return false;
        const JoinKind j = s->from[k].join;
        if ((j == JOIN_LEFT || j == JOIN_RIGHT || j == JOIN_FULL) && k < 31 && s->from[k].on && !s->from[k].on->sub) {
            const uint32_t r = access_reads(sl, s->from[k].on);
            if (r != UINT32_MAX && r >> (k + 1)) {
                db_error(ctx->err, "syntax_error", s->from[k].on->off, "ON clause references tables to its right");
                db_error_hint(ctx->err, "the ON of a LEFT, RIGHT or FULL JOIN can only use the tables joined up to there");
                return false;
            }
        }
    }
    return true;
}

void scan_init(Scan *sc, const SourceList *sl, const FromItem *items, EvalCtx *ctx) {
    memset(sc, 0, sizeof *sc);
    sc->sl = sl;
    sc->items = items;
    sc->ctx = ctx;
    sc->order_col = -1;
    sc->cover_src = -1;
    sc->first_rows = -1;
    sc->order_by = -1;
    const Db *db = ctx->db;
    if (db && db->dry) sc->done = true; /* dry run: binding only, no rows */
    if (sl->n > 1) {
        sc->wide = arena_alloc(ctx->arena, sizeof(Value) * (size_t)(sl->width + 1));
        sc->pos = arena_alloc(ctx->arena, sizeof(long) * (size_t)sl->n);
        sc->matched = arena_alloc(ctx->arena, sizeof(bool) * (size_t)sl->n);
        sc->fills = arena_alloc(ctx->arena, sizeof(bool) * (size_t)sl->n);
        for (int k = 1; k < sl->n; k++) sc->fills[k] = items[k].join == JOIN_LEFT || items[k].join == JOIN_FULL;
        ctx->row = sc->wide;
        JoinKind last = sc->items[sl->n - 1].join;
        sc->rj = last == JOIN_RIGHT || last == JOIN_FULL;
    }
}

void scan_fill(Scan *sc, int k, const Row *r) {
    const Source *s = &sc->sl->src[k];
    Value *dst = sc->wide + s->base;
    const FillCols *few = sc->cols ? sc->cols[k] : NULL;
    if (r && few) { /* (the others stay NULL: nothing reads them) */
        for (int i = 0; i < few->n; i++) dst[few->col[i]] = r->vals[few->col[i]];
        dst[s->t->ncols] = v_int(r->rowid);
    } else if (r) {
        memcpy(dst, r->vals, sizeof(Value) * (size_t)s->t->ncols);
        dst[s->t->ncols] = v_int(r->rowid);
    } else {
        memset(dst, 0, sizeof(Value) * (size_t)(s->t->ncols + 1));
    }
}

/* Nested loops over the sources; level k's ON is checked once levels
 * 0..k are filled. A LEFT JOIN level without any match yields one row of
 * NULLs. */
/* A lateral table function's rows for the current rows of the levels
 * before it (the wide row): the new result's rows move into the
 * source's table. */
static void lateral_run(Scan *sc, int k) {
    const Source *src = &sc->sl->src[k];
    EvalCtx *ctx = sc->ctx;
    const Value *row0 = ctx->row;
    Table *t = src->t;
    if (!sc->past) sc->past = arena_alloc(ctx->arena, sizeof *sc->past * (size_t)sc->sl->n);
    if (!sc->past[k]) {
        FromItem *it = (FromItem *)src->lateral;
        if (!it->past) {
            it->past = table_function_shape(it);
            if (it->past) vec_push(&((Db *)ctx->db)->temps, it->past);
        }
        sc->past[k] = it->past;
    }
    Table *past = t->rb ? NULL : sc->past[k];
    /* the earlier rows stay until the statement ends: grouping and
     * sorting keep values that point into them */
    if (past) {
        for (size_t i = 0; i < t->rows.len; i++) rows_push(past, t->rows.items[i]);
        t->rows.len = 0;
    }
    ctx->row = sc->wide;
    bool ok = true;
    const bool again = past && table_function_again((FromItem *)src->lateral, ctx, t, &ok);
    if (again && !ok) sc->level_failed = true;
    Table *fresh = again ? NULL : table_function((FromItem *)src->lateral, ctx);
    ctx->row = row0;
    if (again) return;
    if (!fresh) {
        sc->level_failed = true;
        fresh = table_function_shape(src->lateral);
    }
    __typeof__(t->rows) keep = t->rows;
    t->rows = fresh->rows;
    fresh->rows = keep;
    table_touch(t);
    /* the earlier rows stay until the statement ends: grouping and
     * sorting keep values that point into them */
    vec_push(&((Db *)ctx->db)->temps, fresh);
}

static void level_start(Scan *sc, int k) {
    sc->pos[k] = -1;
    sc->matched[k] = false;
    if (sc->early) {
        sc->empty &= ~(1ull << (k & 63));
        if (!early_start(sc, k)) {
            sc->empty |= 1ull << (k & 63);
            return;
        }
    }
    if (sc->sl->src[k].lateral) lateral_run(sc, k);
    if (sc->paths) access_level_start(sc, k);
}

static const Row *level_next(Scan *sc, int k) {
    const Table *t = sc->sl->src[k].t;
    if (sc->outer && k == (sc->ord ? sc->ord[0] : 0)) {
        bool ok;
        return scan_next(sc->outer, &ok) ? t->rows.items[sc->outer->cur] : NULL;
    }
    if (k == sc->cover_src) { /* the outermost table in covering index order */
        size_t i = (size_t)++sc->pos[k];
        return i < sc->cover_n ? t->rows.items[sc->cover_ix[sc->rev0 ? sc->cover_n - 1 - i : i]] : NULL;
    }
    if (k == 0 && sc->semi_ix && access_level_scans(sc, 0)) { /* rows the semi-join filter listed */
        size_t i = (size_t)++sc->pos[0];
        return i < sc->semi_n ? t->rows.items[sc->semi_ix[sc->rev0 ? sc->semi_n - 1 - i : i]] : NULL;
    }
    if (sc->rev0 && k == (sc->ord ? sc->ord[0] : 0)) {
        size_t i = (size_t)++sc->pos[k];
        return i < t->rows.len ? t->rows.items[t->rows.len - 1 - i] : NULL;
    }
    if (sc->paths) return access_level_next(sc, k);
    size_t i = (size_t)++sc->pos[k];
    return i < t->rows.len ? t->rows.items[i] : NULL;
}

bool scan_join_by(Scan *sc, const Expr *e, bool desc, int64_t keep) {
    if (sc->sl->n < 2 || sc->rj || sc->started || sc->done || sc->failed) return false;
    const int k = sc->ord ? sc->ord[0] : 0;
    Table *t = sc->sl->src[k].t;
    if (sc->sl->src[k].lateral || t->stream || t->gen) return false;
    const int c = access_level_col(sc->sl, k, e);
    if (c < 0) return false;
    if (sc->cover_src >= 0) { /* (walked along an index as SQLite does: maybe this one) */
        const TableKey *w = sc->cover_src == k && !(sc->by_key && sc->by_key[k] && sc->by_key[k] != sc->walk) ? sc->walk : NULL;
        return w && w->cols[0] == c && !e->coll && !key_coll(t, w, 0) && !(w->desc && w->desc[0]) && desc == sc->rev0;
    }
    int first; /* (WITHOUT ROWID: the rows are in the order of their key) */
    const bool sorted = c == t->ncols || c == t->ipk || (!e->coll && labels_sorted(t, &first, 1) && first == c);
    if (!sorted) return keep > 0 && scan_walk_for(sc, k, e, desc, keep);
    if (!colidx_rowid_ordered(t)) return false;
    for (size_t i = 1; sc->outer && sc->outer->ix && i < sc->outer->ix_n; i++) { /* (an index's rows: of one key, they come by rowid) */
        if (sc->outer->ix[i] < sc->outer->ix[i - 1]) return false;
    }
    if (sc->outer && desc) scan_reverse(sc->outer); /* (a range of rowids, or rows by their column copies) */
    sc->rev0 = desc;
    return true;
}

/* Loops in another order: the inner joins' ONs that can be tested once
 * level L has a row, too. */
static int ons_pass(Scan *sc, int L) {
    for (int j = 1; j < sc->sl->n; j++) {
        if (sc->fills[j] || sc->on_lvl[j] != L) continue;
        const int pass = access_on_passes(sc, j);
        if (pass != 1) return pass;
    }
    return 1;
}

/* After the loops of a RIGHT / FULL JOIN: the last item's rows that
 * matched nothing, each with NULLs for the items before it. */
static bool right_unmatched(Scan *sc) {
    int n = sc->sl->n;
    const Table *t = sc->sl->src[n - 1].t;
    if (!sc->rj_phase) {
        sc->rj_phase = true;
        sc->rj_pos = 0;
    }
    while (sc->rj_pos < t->rows.len) {
        const Row *r = t->rows.items[sc->rj_pos++];
        if (sc->rj_hit && rowid_has(sc->rj_hit, r->rowid)) continue;
        for (int j = 0; j < n - 1; j++) scan_fill(sc, j, NULL);
        scan_fill(sc, n - 1, r);
        return true;
    }
    sc->rj_hit = NULL;
    return false;
}

static bool scan_next_join(Scan *sc, bool *ok) {
    const SourceList *sl = sc->sl;
    int n = sl->n;
    int L; /* loop level; its source is k */
    if (sc->rj_phase) return right_unmatched(sc);
    if (!sc->started) {
        sc->started = true;
        const Db *db = sc->ctx->db;
        if (db && db->plan) access_plan_note(sc);
        if (!ahead_plan(sc)) {
            *ok = false;
            return false;
        }
        L = 0;
        level_start(sc, sc->ord ? sc->ord[0] : 0);
    } else {
        L = n - 1;
    }
    const int64_t give_up = sc->ctx->db ? ((const Db *)sc->ctx->db)->give_up : 0;
    for (;;) {
        if (give_up && !(++sc->steps & 1023) && pipeline_now() > give_up) {
            db_error_none(sc->ctx->err);
            sc->ctx->err->set = true;
            *ok = false;
            return false;
        }
        int k = sc->ord ? sc->ord[L] : L;
        const Row *r = sc->empty >> (k & 63) & 1 ? NULL : level_next(sc, k);
        bool produced = false;
        if (sc->early_first && r && L == 0 && !early_row(sc, r)) continue;
        if (sc->ahead && r && L == 0) ahead_fetch(sc); /* (rows that pass: where few do, few are fetched) */
        if (r && L == 0 && sc->semi && !access_semi_pass(sc->semi, r)) continue;
        if (r) {
            scan_fill(sc, k, r);
            if (sc->now) sc->now[k] = r;
            if (sc->early_more && !early_tests(sc, L)) {
                *ok = false;
                return false;
            }
            if (sc->early && !sc->fills[k] && !early_where(sc, L, r)) continue;
            if (sc->items[k].on && (!sc->ord || sc->fills[k])) {
                const int pass = access_on_passes(sc, k);
                if (pass < 0) {
                    *ok = false;
                    return false;
                }
                if (!pass) continue;
            }
            sc->matched[k] = true; /* (a LEFT JOIN's row that another ON drops is no missing one) */
            if (sc->none_wanted >> (k & 63) & 1) {
                L--;
                continue;
            }
            produced = true;
        } else if (sc->fills[k] && !sc->matched[k]) {
            sc->matched[k] = true;
            scan_fill(sc, k, NULL);
            if (sc->now) sc->now[k] = NULL;
            produced = true;
        }
        if (produced && sc->ord) {
            const int pass = ons_pass(sc, L);
            if (pass < 0) {
                *ok = false;
                return false;
            }
            if (!pass) continue;
        }
        if (produced && (sc->early_at >> (L & 63) & 1) && !early_pass(sc, L, r)) continue;
        if (r && produced && sc->rj && k == n - 1) { /* (a RIGHT / FULL JOIN row that matched) */
            if (!sc->rj_hit) sc->rj_hit = arena_alloc(sc->ctx->arena, sizeof *sc->rj_hit);
            rowid_add(sc->rj_hit, sc->ctx->arena, r->rowid);
        }
        if (produced) {
            if (L == n - 1) {
                sc->alike = sc->counts && r ? access_level_rest(sc, k) : 1;
                if (sc->early_more && !early_look(sc)) {
                    *ok = false;
                    return false;
                }
                return true;
            }
            L++;
            k = sc->ord ? sc->ord[L] : L;
            level_start(sc, k);
            if (sc->level_failed) {
                *ok = false;
                return false;
            }
            if (sc->paths && access_level_void(sc, k)) return false;
            continue;
        }
        if (L == 0) return sc->rj && right_unmatched(sc);
        L--;
    }
}

/* EXPLAIN QUERY PLAN: the path a one-table scan ends up with, if no
 * narrowing step noted one. */
static void plan_scan(Scan *sc) {
    const Source *src = &sc->sl->src[0];
    if (!sc->narrowed) {
        plan_note(sc->ctx->db, "SCAN %s", src->name);
    } else if (sc->order_col >= 0) {
        char ix[160];
        colidx_describe(src->t, sc->order_col, ix, sizeof ix);
        if (sc->covering) plan_note(sc->ctx->db, "SCAN %s USING COVERING %s", src->name, ix);
        else plan_note(sc->ctx->db, "SCAN %s USING %s (in ORDER BY order)", src->name, ix);
    }
}

/* A statement's working memory (its arena: sort buffers, temporary
 * tables, intermediate values) is capped, so a query over a huge join
 * fails with too_complex instead of the process running out of memory
 * (a sorted 300 x 300 x 300 self-join without LIMIT). Checked per row. */
#define STMT_MEMORY_MAX ((size_t)1536 << 20)

static bool memory_left(Scan *sc) {
    if (sc->ctx->arena->total <= STMT_MEMORY_MAX) return true;
    db_error(sc->ctx->err, "too_complex", ERR_AT_STATEMENT, "the statement needs more than %zu MB of memory", STMT_MEMORY_MAX >> 20);
    db_error_hint(sc->ctx->err, "statements are limited to %zu MB of working memory; add a LIMIT or a narrower WHERE",
                  STMT_MEMORY_MAX >> 20);
    return false;
}

bool scan_next(Scan *sc, bool *ok) {
    *ok = !sc->failed;
    if (sc->done || sc->failed) return false;
    if (sc->ctx->arena->total > STMT_MEMORY_MAX && !memory_left(sc)) {
        *ok = false;
        sc->done = true;
        return false;
    }
    const SourceList *sl = sc->sl;
    if (sl->n == 0) {
        sc->done = true;
        return true;
    }
    if (sl->n == 1) {
        Table *t = sl->src[0].t;
        if (!sc->started) {
            sc->started = true;
            const Db *db = sc->ctx->db;
            if (db && db->plan) plan_scan(sc);
            if (scan_cc_any(sc) || sc->cc_where) scan_cc_start(sc, t);
        }
        size_t i = sc->next;
        if (sc->cc_on) {
            i = scan_cc_next(sc, t);
            if (i >= t->rows.len) {
                sc->done = true;
                return false;
            }
            sc->cur = i;
            const Row *r = t->rows.items[i];
            sc->ctx->row = r->vals;
            sc->ctx->rowid = r->rowid;
            return true;
        }
        if (sc->ix && !sc->reverse) {
            /* listed rows are spread over memory: fetch the list entry's
             * row pointer 16 ahead and the row block 8 ahead */
            size_t nx = sc->next;
            if (!nx && sc->ix_n > 1) { /* the first ones at once */
                size_t few = sc->ix_n < 16 ? sc->ix_n : 16;
                for (size_t x = 0; x < few; x++) __builtin_prefetch(&t->rows.items[sc->ix[x]]);
                if (few > 8) few = 8;
                for (size_t x = 0; x < few; x++) {
                    if (sc->ix[x] < t->rows.len) __builtin_prefetch(t->rows.items[sc->ix[x]]);
                }
            }
            if (nx + 16 < sc->ix_n) __builtin_prefetch(&t->rows.items[sc->ix[nx + 16]]);
            if (nx + 8 < sc->ix_n && sc->ix[nx + 8] < t->rows.len) __builtin_prefetch(t->rows.items[sc->ix[nx + 8]]);
            i = nx < sc->ix_n ? sc->ix[nx] : SIZE_MAX;
        } else if (sc->ix) i = sc->next < sc->ix_n ? sc->ix[sc->ix_n - 1 - sc->next] : SIZE_MAX;
        else if (sc->reverse) i = sc->next < sc->rev_hi - sc->rev_lo ? sc->rev_hi - 1 - sc->next : SIZE_MAX;
        else if (sc->narrowed && sc->next >= sc->end) i = SIZE_MAX;
        if (i == t->rows.len && t->gen && !sc->ix && !sc->reverse && !sc->narrowed) {
            while (i >= t->rows.len && cte_gen_more(t, ok)) { /* a recursive CTE's next rows */
            }
            if (!*ok) {
                sc->done = true;
                return false;
            }
        }
        if (i >= t->rows.len) {
            if (!t->stream || !cold_next(sc, ok)) {
                sc->done = true;
                return false;
            }
            i = sc->next = 0;
        }
        sc->next++;
        sc->cur = i;
        const Row *r = t->rows.items[i];
        sc->ctx->row = r->vals;
        sc->ctx->rowid = r->rowid;
        return true;
    }
    if (!(sc->resorts && sc->sqlite_ord ? join_resorted(sc, scan_next_join, ok) : scan_next_join(sc, ok))) {
        sc->done = true;
        return false;
    }
    sc->exact = sc->sorted || access_where_holds(sc);
    return true;
}
