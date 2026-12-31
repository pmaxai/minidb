/* FROM lists: opening the sources (tables, WITH tables, subqueries, views,
 * table functions, system tables) as tables, and what joins say of their
 * columns (USING, NATURAL, ON). scan.c iterates over their rows. See exec_int.h. */
#include "exec_int.h"
#include "astwalk.h"
#include "cold.h"
#include "cold_write.h"
#include "cteown.h"
#include "hub.h"
#include "model.h"
#include "pragma.h"
#include "rows.h"
#include "store.h"
#include "unread.h"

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
    Table *t = ts->t;
    if (ts->blank && t->rows.len) {
        Row *r = t->rows.items[0];
        row_ref(r);
        rows_push(t, r);
        table_touch_grown(t, 1);
        return true;
    }
    if (ts->reals) vals = as_reals(ts->t, vals, &ts->as_reals, &ts->db->stmt_arena);
    table_insert_bulk(&ts->rows, ts->t, vals, ts->t->last_rowid + 1);
    return true;
}

static bool same_text(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* A subquery in FROM that SQLite folds into the query (then its table's
 * loops count) rather than storing its rows. */
static bool folds(const Select *q) {
    for (int i = 0; i < q->ncols; i++) {
        if (has_window(q->cols[i].e) || agg_find(q->cols[i].e)) return false;
    }
    return !q->distinct && !q->ngroup && !q->limit && !q->compound && !q->having && !q->nvalues && q->nfrom == 1;
}

/* Which columns of t, the rows of s, does SQLite work out where they are
 * read (Column.worked)? */
static void note_worked(Table *t, const Select *s) {
    t->folds = folds(s);
    for (int c = 0; c < t->ncols && c < s->nres && s->res; c++) {
        const Expr *e = s->res[c];
        while (e->kind == EX_COLLATE) e = e->a;
        t->cols[c].worked = t->folds && e->kind != EX_COLUMN;
    }
}

static Table *cte_table(Db *db, Cte *c, const FromItem *it, EvalCtx *ctx, bool lazy) {
    if (c->working) return c->working;
    if (c->table) cte_gen_reader(c->table, ctx);
    if (c->table && c->table->gen && !lazy) { /* read again: the rows the first reader has not asked for yet too */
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
    const bool alone = c->reads == 1 && !c->stored && !cte_is_recursive(c);
    if (alone) push_into(ctx, it, w, c->cols, c->cols ? c->ncols : 0, c->scope);
    if (alone) unread_note(ctx, it, w, c->cols, c->cols ? c->ncols : 0, c->scope);
    CtesHidden hidden = ctes_hide(db, c->scope);
    if (cte_is_recursive(c)) {
        t = cte_recursive(db, c, ctx, lazy && !db->dry && !db->plan);
    } else {
        if (alone) fold_idle_order(ctx->sel, w);
        TableSink ts = {.db = db, .cte = c, .blank = alone && unread_all(ctx, it, w, c->cols, c->cols ? c->ncols : 0, c->scope)};
        RowSink sink = {.begin = table_sink_begin, .row = table_sink_row, .ud = &ts, .err = ctx->err, .typed = true};
        t = run_select(db, w, &sink, ctx->err, (EvalCtx *)c->outer) ? ts.t : NULL;
        row_bulk_end(&ts.rows);
        if (t) t->expected = w->expected;
        if (t && alone) note_worked(t, w);
    }
    ctes_show(db, hidden);
    c->busy = false;
    if (!db->dry) c->table = t; /* a dry run's empty result is not the CTE's */
    if (!db->dry && t) {
        t->made_for = it->off + 1;
        t->made_in = ctx->parent && ctx->parent->sel ? ctx->parent->sel->off + 1 : 0;
    }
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

/* Whether s reads its only source it row by row, and may stop early: one
 * FROM item, LIMIT (or only the first row is wanted: a scalar subquery,
 * EXISTS), no ORDER BY, GROUP BY, HAVING, DISTINCT, aggregates or window
 * functions (a recursive CTE there makes its rows as the scan asks, so the
 * outer LIMIT ends its recursion, as SQLite). */
static bool streams_alone(const Select *s, const FromItem *it) {
    if (!s || s->nfrom != 1 || &s->from[0] != it || !(s->limit || s->one_row || s->no_values) || s->compound || s->values || s->distinct ||
        s->ngroup || s->having || s->norder) {
        return false;
    }
    for (int i = 0; i < s->ncols; i++) {
        if (agg_find(s->cols[i].e) || has_window(s->cols[i].e)) return false;
    }
    return true;
}

/* Notes how SQLite reads t, the rows of s: how many it expects, whether it
 * folds s, and which columns it does not leave out if nobody reads them
 * (Column.kept): then also those of ORDER BY. */
static void note_made(Table *t, const Select *s) {
    const bool all = select_needs_all(s);
    t->expected = s->expected;
    note_worked(t, s);
    for (int c = 0; c < t->ncols; c++) t->cols[c].kept = all;
    for (int i = 0; i < s->norder && !all; i++) {
        const Expr *e = s->order[i].e;
        int c = -1;
        if (s->order_ref) c = s->order_ref[i];
        else if (e->kind == EX_LITERAL && e->lit.type == VT_INT) c = (int)e->lit.u.i - 1;
        else if (e->kind == EX_COLUMN) c = table_find_column(t, e->name);
        if (c >= 0 && c < t->ncols) t->cols[c].kept = true;
    }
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
    if (ts.t) ts.t->unsteady = s->no_memo, note_made(ts.t, s);
    return ts.t != NULL;
}

static Table *open_source(Db *db, FromItem *it, EvalCtx *ctx) {
    if (it->sub) {
        push_into(ctx, it, it->sub, it->names ? it->names->cols : NULL, it->names ? it->names->ncols : 0, db->ctes.len);
        fold_idle_order(ctx->sel, it->sub);
        unread_note(ctx, it, it->sub, it->names ? it->names->cols : NULL, it->names ? it->names->ncols : 0, db->ctes.len);
        const bool blank = unread_all(ctx, it, it->sub, it->names ? it->names->cols : NULL, it->names ? it->names->ncols : 0, db->ctes.len);
        TableSink ts = {.db = db, .cte = it->names, .same_names = it->sub->nested, .blank = blank};
        RowSink sink = {.begin = table_sink_begin, .row = table_sink_row, .ud = &ts, .err = ctx->err, .typed = true};
        /* a FROM subquery sees the enclosing queries, not its siblings */
        it->sub->reader = ctx->sel;
        const bool ok = run_select(db, it->sub, &sink, ctx->err, ctx->parent);
        row_bulk_end(&ts.rows);
        if (ts.t) note_made(ts.t, it->sub);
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
            if (cte_only_reader(ctx, it, c) || cte_own_query(ctx, it, c)) return open_source(db, it, ctx);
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
    if (t && t->view_sql && it->indexed_by && *it->indexed_by) {
        db_error(ctx->err, "syntax_error", it->indexed_by_off, "no such index: %s", it->indexed_by);
        return NULL;
    }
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
/* Is there a RIGHT or FULL JOIN in FROM? (With joins behind it, it is in the
 * first item, as if in brackets.) */
static bool has_outer(const FromItem *items, int n) {
    for (int j = 1; j < n; j++) {
        if (items[j].join == JOIN_RIGHT || items[j].join == JOIN_FULL) return true;
    }
    return items[0].sub && items[0].sub->nested && has_outer(items[0].sub->from, items[0].sub->nfrom);
}

/* Which table of a join in brackets, from 1, is called name? Brackets in it
 * count as one, but for the first. */
static int table_place(const Select *q, const char *name, int *n) {
    for (int i = 0; i < q->nfrom; i++) {
        const FromItem *it = &q->from[i];
        const bool nested = it->sub && it->sub->nested;
        int in = 0;
        if (nested && !i) {
            if ((in = table_place(it->sub, name, n)) != 0) return in;
            continue;
        }
        ++*n;
        if (nested ? table_place(it->sub, name, &in) : same_text(it->alias ? it->alias : it->sub ? "" : it->name, name)) return *n;
    }
    return 0;
}

/* Does the join q, whose rows s has, have column `name` in another table, too, than that of column c? */
static bool two_tables(const Source *s, const Select *q, const char *name, int c) {
    if (!s->from || !q || !s->from[c]) return false;
    int n = 0;
    const int first = table_place(q, s->from[c], &n);
    while ((c = source_column(s, NULL, name, c + 1)) >= 0) {
        n = 0;
        if (s->from[c] && table_place(q, s->from[c], &n) != first) return true;
    }
    return false;
}

static bool joined_using(const FromItem *it, const char *name) {
    for (int i = 0; i < it->nusing; i++) {
        if (same_text(it->using_cols[i], name)) return true;
    }
    return false;
}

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
    const bool outer = has_outer(items, sl->n);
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
        for (int j = lk; j < k && outer; j++) { /* (beside a RIGHT or FULL JOIN SQLite asks for the only one there is) */
            if (j == lk ? j || !two_tables(&sl->src[j], items[j].sub, name, lc) : source_column(&sl->src[j], NULL, name, 0) < 0 || joined_using(&items[j], name)) continue;
            db_error(err, "ambiguous_column", it->using_offs[u], "ambiguous reference to %s in USING()", name);
            db_error_hint(err, "write ON with the tables' names, as ON a.%s = b.%s", name, name);
            return false;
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
bool item_same_again(Db *db, const FromItem *it, const Table *t, const EvalCtx *ctx) {
    if (db->dry || (db->changing && item_reads_changing(db, ctx->sel, it))) return false;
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
    if (t && !t->gen && item_same_again(db, it, t, ctx)) it->kept = t;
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
        sl->src[k].again = t->made_for && t->made_for != it->off + 1 && t->made_in != s->off + 1; /* (a subquery in WHERE comes later in SQLite) */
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
