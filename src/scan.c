/* FROM lists: building the sources and iterating over joined rows
 * (nested loops). See exec_int.h. */
#include "colcache.h"
#include "colindex.h"
#include "fts_index.h"
#include "fts_match.h"
#include "fts_query.h"
#include "exec_int.h"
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
        table_add_column(ts->t, ts->cte && ts->cte->cols ? ts->cte->cols[i] : names[i], "");
        /* SQLite: a result column compares with its expression's affinity */
        if (k->aff && k->aff[i] < 0) ts->t->cols[i].no_aff = true;
        else if (k->aff) ts->t->cols[i].aff = (Affinity)k->aff[i];
    }
    return true;
}

bool table_sink_row(RowSink *k, const Value *vals) {
    TableSink *ts = k->ud;
    table_insert(ts->t, vals);
    return true;
}

static Table *cte_open(Db *db, Cte *c, EvalCtx *ctx, bool lazy) {
    if (c->working) return c->working;
    if (c->table && c->table->gen) { /* read again: the rows the first reader has not asked for yet too */
        bool ok = true;
        while (cte_gen_more(c->table, &ok)) {
        }
        if (!ok) return NULL;
    }
    if (c->table) return c->table;
    Select *w = c->sel;
    if (c->busy) {
        db_error(ctx->err, "syntax_error", ERR_AT_STATEMENT, "circular reference: %s", c->name);
        return NULL;
    }
    c->busy = true;
    Table *t;
    if (cte_is_recursive(c)) {
        t = cte_recursive(db, c, ctx, lazy && !db->dry && !db->plan);
    } else {
        TableSink ts = {db, NULL, c};
        RowSink sink = {table_sink_begin, table_sink_row, &ts, ctx->err, NULL};
        t = run_select(db, w, &sink, ctx->err, ctx->parent) ? ts.t : NULL;
    }
    c->busy = false;
    if (!db->dry) c->table = t; /* a dry run's empty result is not the CTE's */
    return t;
}

static bool has_window(const Expr *e) {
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
    TableSink ts = {db, NULL, NULL};
    RowSink sink = {table_sink_begin, table_sink_row, &ts, err, NULL};
    if (!run_select(db, s, &sink, err, NULL)) return false; /* (a view sees no enclosing query) */
    *out = ts.t;
    return ts.t != NULL;
}

static Table *open_source(Db *db, FromItem *it, EvalCtx *ctx) {
    if (it->sub) {
        TableSink ts = {db, NULL, NULL};
        RowSink sink = {table_sink_begin, table_sink_row, &ts, ctx->err, NULL};
        /* a FROM subquery sees the enclosing queries, not its siblings */
        if (!run_select(db, it->sub, &sink, ctx->err, ctx->parent)) return NULL;
        return ts.t;
    }
    if (it->is_func) {
        Table *t = table_function(it, ctx);
        if (t) vec_push(&db->temps, t);
        return t;
    }
    for (size_t i = db->ctes.len; i-- > 0;) {
        Cte *c = db->ctes.items[i];
        if (ascii_casecmp_n(c->name, strlen(c->name), it->name, strlen(it->name)) == 0) {
            return cte_open(db, c, ctx, streams_alone(ctx->sel, it));
        }
    }
    Table *t = db_table(db, it->name);
    if (t && t->view_sql) return view_open(db, t, it->off, ctx);
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_methods", 14) == 0) {
        t = methods_table();
        vec_push(&db->temps, t);
    }
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_models", 13) == 0) {
        t = models_table();
        vec_push(&db->temps, t);
    }
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_branches", 15) == 0) {
        t = branches_table(db);
        vec_push(&db->temps, t);
    }
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_sessions", 15) == 0) {
        t = hub_sessions_table(db);
        vec_push(&db->temps, t);
    }
    if (!t && ascii_casecmp_n(it->name, strlen(it->name), "minidb_schema", 13) == 0) {
        t = schema_table(db);
        vec_push(&db->temps, t);
    }
    if (!t) {
        db_error(ctx->err, "no_such_table", it->off, "no such table: %s", it->name);
        table_list_hint(db, ctx->err, it->name);
    }
    return t;
}

void table_list_hint(Db *db, DbError *err, const char *want) {
    NameHint h;
    name_hint_init(&h, want);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) name_hint_add(&h, ((const Table *)e->value)->name);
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
        for (int j = 0; j < k && !common; j++) {
            int lc = table_find_column(sl->src[j].t, r->cols[c].name);
            common = lc >= 0 && !(sl->src[j].hidden && sl->src[j].hidden[lc]);
        }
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
        int rc = table_find_column(r->t, name);
        int lk = -1, lc = -1;
        for (int j = 0; j < k && lk < 0; j++) {
            int c = table_find_column(sl->src[j].t, name);
            if (c >= 0 && !(sl->src[j].hidden && sl->src[j].hidden[c])) {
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
        if (!build) continue;
        Expr *eq = arena_alloc(a, sizeof(Expr));
        eq->kind = EX_BINARY;
        eq->op = OP_EQ;
        eq->off = it->using_offs[u];
        eq->a = column_ref(a, sl, lk, lc, eq->off);
        eq->b = column_ref(a, sl, k, rc, eq->off);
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
    if (it->nargs > 1 || (left && it->nargs && (it->nusing || it->natural))) {
        db_error(ctx->err, it->nargs > 1 ? "wrong_argument_count" : "syntax_error", it->off,
                 it->nargs > 1 ? "too many arguments to fts5 table %s()" : "%s('query') in a LEFT JOIN with USING or NATURAL",
                 it->name);
        if (it->nargs > 1) db_error_hint(ctx->err, "%s('query') takes one argument, the MATCH query", it->name);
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

bool build_sources(Db *db, Select *s, SourceList *sl, EvalCtx *ctx) {
    Arena *a = ctx->arena;
    memset(sl, 0, sizeof *sl);
    sl->n = s->nfrom;
    sl->src = arena_alloc(a, sizeof(Source) * (size_t)(s->nfrom + 1));
    for (int k = 0; k < s->nfrom; k++) {
        FromItem *it = &s->from[k];
        if (!fts_table_call(db, s, k, ctx)) return false;
        if (it->is_func && !it->lateral && lateral_args(db, s, it, sl, k, ctx) < 0) return false;
        if (k > 0 && it->lateral) {
            /* json_each(t.col): run again for each row of the items before */
            Table *t = table_function_shape(it);
            if (!t) return db_error(ctx->err, "no_such_table", it->off, "no such table-valued function: %s", it->name);
            vec_push(&db->temps, t);
            sl->src[k].t = t;
            sl->src[k].lateral = it;
            sl->src[k].name = it->alias ? it->alias : t->name;
            sl->src[k].base = sl->width;
            sl->width += t->ncols + 1;
            continue;
        }
        Table *t = open_source(db, it, ctx);
        if (!t) return false;
        sl->src[k].t = t;
        sl->src[k].name = it->alias ? it->alias : t->name;
        if (it->sub && !it->alias) sl->src[k].name = "";
        sl->src[k].base = sl->width;
        sl->width += t->ncols + 1;
    }
    /* USING columns refer to earlier sources, so wide offsets must exist;
     * with one source there is no join to apply. */
    for (int k = 1; k < s->nfrom; k++) {
        if (s->from[k].natural && !s->from[k].nusing && !s->from[k].on) natural_using(a, sl, &s->from[k], k);
        if (s->from[k].nusing && !apply_using(a, sl, s->from, k, ctx->err)) return false;
        if (s->from[k].nusing) continue; /* ON built from USING is bound */
        if (!bind_expr(s->from[k].on, sl, ctx->err)) return false;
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
    const Db *db = ctx->db;
    if (db && db->dry) sc->done = true; /* dry run: binding only, no rows */
    if (sl->n > 1) {
        sc->wide = arena_alloc(ctx->arena, sizeof(Value) * (size_t)(sl->width + 1));
        sc->pos = arena_alloc(ctx->arena, sizeof(long) * (size_t)sl->n);
        sc->matched = arena_alloc(ctx->arena, sizeof(bool) * (size_t)sl->n);
        ctx->row = sc->wide;
    }
}

static void fill(Scan *sc, int k, const Row *r) {
    const Source *s = &sc->sl->src[k];
    Value *dst = sc->wide + s->base;
    if (r) {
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
    ctx->row = sc->wide;
    Table *fresh = table_function((FromItem *)src->lateral, ctx);
    ctx->row = row0;
    Table *t = src->t;
    if (!fresh) {
        sc->lateral_failed = true;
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
    if (sc->sl->src[k].lateral) lateral_run(sc, k);
    if (sc->paths) access_level_start(sc, k);
}

static const Row *level_next(Scan *sc, int k) {
    const Table *t = sc->sl->src[k].t;
    if (k == sc->cover_src) { /* the outermost table in covering index order */
        size_t i = (size_t)++sc->pos[k];
        return i < sc->cover_n ? t->rows.items[sc->cover_ix[i]] : NULL;
    }
    if (k == 0 && sc->semi_ix && access_level_scans(sc, 0)) { /* rows the semi-join filter listed */
        size_t i = (size_t)++sc->pos[0];
        return i < sc->semi_n ? t->rows.items[sc->semi_ix[i]] : NULL;
    }
    if (sc->paths) return access_level_next(sc, k);
    size_t i = (size_t)++sc->pos[k];
    return i < t->rows.len ? t->rows.items[i] : NULL;
}

/* The ON of every item, once all levels are filled (a reordered inner
 * join: ONs are plain conditions then). */
static int ons_pass(Scan *sc) {
    for (int j = 1; j < sc->sl->n; j++) {
        Expr *on = sc->items[j].on;
        if (!on) continue;
        Value w;
        if (!eval_expr(sc->ctx, on, &w)) return -1;
        if (value_truth(w) != 1) return 0;
    }
    return 1;
}

static bool scan_next_join(Scan *sc, bool *ok) {
    const SourceList *sl = sc->sl;
    int n = sl->n;
    int L; /* loop level; its source is k */
    if (!sc->started) {
        sc->started = true;
        const Db *db = sc->ctx->db;
        if (db && db->plan) access_plan_note(sc);
        L = 0;
        level_start(sc, sc->ord ? sc->ord[0] : 0);
    } else {
        L = n - 1;
    }
    for (;;) {
        int k = sc->ord ? sc->ord[L] : L;
        const Row *r = level_next(sc, k);
        bool produced = false;
        if (r && L == 0 && sc->semi && !access_semi_pass(sc->semi, r)) continue;
        if (r) {
            fill(sc, k, r);
            if (sc->ord) {
                if (L == n - 1) {
                    int pass = ons_pass(sc);
                    if (pass < 0) {
                        *ok = false;
                        return false;
                    }
                    if (!pass) continue;
                }
            } else if (sc->items[k].on) {
                Value w;
                if (!eval_expr(sc->ctx, sc->items[k].on, &w)) {
                    *ok = false;
                    return false;
                }
                if (value_truth(w) != 1) continue;
            }
            sc->matched[k] = true;
            produced = true;
        } else if (sc->items[k].join == JOIN_LEFT && !sc->matched[k] && !sc->ord) {
            sc->matched[k] = true;
            fill(sc, k, NULL);
            produced = true;
        }
        if (produced) {
            if (L == n - 1) return true;
            L++;
            level_start(sc, sc->ord ? sc->ord[L] : L);
            if (sc->lateral_failed) {
                *ok = false;
                return false;
            }
            continue;
        }
        if (L == 0) return false;
        L--;
    }
}

/* The integer a `rowid = constant` term of an AND chain compares with. */
static bool rowid_term(const Expr *w, const Table *t, EvalCtx *ctx, int64_t *key) {
    if (!w || w->kind != EX_BINARY) return false;
    if (w->op == OP_AND) return rowid_term(w->a, t, ctx, key) || rowid_term(w->b, t, ctx, key);
    if (w->op != OP_EQ) return false;
    const Expr *col = w->a, *k = w->b;
    if (col->kind != EX_COLUMN) {
        col = w->b;
        k = w->a;
    }
    if (col->kind != EX_COLUMN || col->depth != 0 || !(col->col == -1 || col->col == t->ipk) || !k->konst) {
        return false;
    }
    Value v;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, k, &v);
    ctx->err = saved;
    if (!ok || v.type != VT_INT) return false;
    *key = v.u.i;
    return true;
}

static bool numeric_aff(int a) {
    return a == AFF_NUMERIC || a == AFF_INTEGER || a == AFF_REAL;
}

/* An `indexed column = constant` term of an AND chain: the column, and the
 * constant converted as SQLite's comparison affinity converts it, so rows
 * match exactly when their stored value compares equal to *key. A term
 * whose comparison would convert the column's values is not used. */
/* Fixed while this query runs once: constants and the enclosing queries'
 * columns, or expressions of them (a correlated subquery's key). */
static bool outer_fixed(const Expr *e) {
    if (!e || e->konst) return true;
    if (e->kind == EX_COLUMN) return e->depth > 0;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS || e->win || e->kind == EX_STAR) return false;
    if (e->kind == EX_FUNC && !e->fdef) return false;
    if (e->kind == EX_MATCH || e->kind == EX_FTS_AUX) return false;
    if (!outer_fixed(e->a) || !outer_fixed(e->b) || !outer_fixed(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!outer_fixed(e->args[i])) return false;
    }
    return true;
}

static bool no_aff(int a) {
    return a == -1 || a == AFF_NONE; /* BLOB affinity compares as none */
}

static bool index_term(const Expr *w, Table *t, EvalCtx *ctx, int *colno, Value *key, const Expr **term) {
    if (!w || w->kind != EX_BINARY) return false;
    if (w->op == OP_AND) {
        return index_term(w->a, t, ctx, colno, key, term) || index_term(w->b, t, ctx, colno, key, term);
    }
    if (w->op != OP_EQ || w->coll) return false; /* (column indexes are in BINARY order) */
    const Expr *col = w->a, *k = w->b;
    if (col->kind != EX_COLUMN || col->depth != 0) {
        col = w->b;
        k = w->a;
    }
    if (col->kind != EX_COLUMN || col->depth != 0 || col->col < 0 || col->col == t->ipk || !outer_fixed(k)) {
        return false;
    }
    int kaff = k->kind == EX_COLUMN ? k->aff : k->kind == EX_CAST ? k->cast_aff : -1;
    if (numeric_aff(kaff) && !numeric_aff(col->aff)) return false;
    if (no_aff(col->aff) && kaff == AFF_TEXT) return false; /* the column side would become text */
    if (!colidx_covers(t, col->col)) {
        /* a correlated subquery runs once per outer row: an automatic
         * index (sorted the second time it is wanted) beats a scan each */
        if (k->konst || t->auto_index || t->rows.len < 256) return false;
        TableKey ak = {.cols = xmalloc(sizeof(int)), .n = 1}; /* automatic: never listed */
        ak.cols[0] = col->col;
        vec_push(&t->auto_keys, ak);
    }
    Value v;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, k, &v);
    ctx->err = saved;
    if (!ok) return false; /* WHERE reports it */
    if (numeric_aff(col->aff) && !numeric_aff(kaff)) v = apply_affinity(ctx->arena, v, AFF_NUMERIC);
    else if (col->aff == AFF_TEXT && no_aff(kaff)) v = apply_affinity(ctx->arena, v, AFF_TEXT);
    *colno = col->col;
    *key = v;
    *term = w;
    return true;
}

/* A range term on the rowid (col -1) or an indexed column: bounds with
 * the constants converted as the comparisons convert them. */
typedef struct {
    int col;
    const Value *lo, *hi; /* NULL = no bound */
    bool lo_strict, hi_strict;
    Value lov, hiv;
    const Expr *term; /* the WHERE term it came from */
    int aff;          /* the column's affinity */
} RangeTerm;

static bool range_col(const Expr *c, const Table *t, int *col) {
    if (c->kind != EX_COLUMN || c->depth != 0) return false;
    if (c->col == -1 || c->col == t->ipk) *col = -1;
    else if (c->col >= 0 && colidx_covers(t, c->col)) *col = c->col;
    else return false;
    return true;
}

static bool range_value(const Expr *c, int col, const Expr *k, EvalCtx *ctx, Value *v) {
    if (!k->konst) return false;
    int fa = col < 0 ? AFF_INTEGER : c->aff, kaff = k->kind == EX_CAST ? k->cast_aff : -1;
    if (numeric_aff(kaff) && !numeric_aff(fa)) return false;
    if (fa == -1 && kaff == AFF_TEXT) return false;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, k, v);
    ctx->err = saved;
    if (!ok) return false;
    if (numeric_aff(fa) && !numeric_aff(kaff)) *v = apply_affinity(ctx->arena, *v, AFF_NUMERIC);
    else if (fa == AFF_TEXT && kaff == -1) *v = apply_affinity(ctx->arena, *v, AFF_TEXT);
    return true;
}

static bool range_term(const Expr *w, const Table *t, EvalCtx *ctx, RangeTerm *r) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return range_term(w->a, t, ctx, r) || range_term(w->b, t, ctx, r);
    memset(r, 0, sizeof *r);
    if ((w->kind == EX_BETWEEN || w->kind == EX_BINARY) && w->coll) return false; /* (BINARY index order) */
    if (w->kind == EX_BETWEEN) {
        if (w->negated || !range_col(w->a, t, &r->col) || !range_value(w->a, r->col, w->b, ctx, &r->lov) ||
            !range_value(w->a, r->col, w->c, ctx, &r->hiv)) {
            return false;
        }
        r->lo = &r->lov;
        r->hi = &r->hiv;
        r->term = w;
        r->aff = r->col < 0 ? AFF_INTEGER : w->a->aff;
        return true;
    }
    if (w->kind != EX_BINARY || w->op < OP_LT || w->op > OP_GE) return false;
    OpKind op = w->op;
    const Expr *c = w->a, *k = w->b;
    if (!range_col(c, t, &r->col)) { /* constant op column: flip */
        c = w->b;
        k = w->a;
        op = op == OP_LT ? OP_GT : op == OP_LE ? OP_GE : op == OP_GT ? OP_LT : OP_LE;
        if (!range_col(c, t, &r->col)) return false;
    }
    bool upper = op == OP_LT || op == OP_LE;
    if (!range_value(c, r->col, k, ctx, upper ? &r->hiv : &r->lov)) return false;
    if (upper) r->hi = &r->hiv, r->hi_strict = op == OP_LT;
    else r->lo = &r->lov, r->lo_strict = op == OP_GT;
    r->term = w;
    r->aff = r->col < 0 ? AFF_INTEGER : c->aff;
    return true;
}

static bool plain_number(const Value *v) { return !v || v->type == VT_INT || (v->type == VT_REAL && v->u.r == v->u.r); }

/* The range's rows are exactly WHERE's: WHERE is this one term, on a
 * column with numeric affinity, with number bounds. Index order
 * (value_compare) puts NULL first, then the numbers (compared as the term
 * compares them), then text and blobs, which the term finds greater than
 * any number (true for > and >=, false for < and <=): the same rows as
 * the slice. Only NULL (the term is never true) sits in a slice without
 * a lower bound, so an indexed column needs one (rowids are never NULL). */
static bool range_exact(const Expr *where, const RangeTerm *r) {
    return where == r->term && numeric_aff(r->aff) && plain_number(r->lo) && plain_number(r->hi) &&
           (r->lo || r->col < 0);
}

/* EXPLAIN QUERY PLAN text of a range's bounds, as SQLite writes them. */
static const char *range_text(const RangeTerm *r) {
    if (r->lo && r->hi) return ">? AND <?";
    return r->lo ? ">?" : "<?";
}

static bool narrow_by_range(Scan *sc, Table *t, const Expr *where) {
    RangeTerm r;
    if (!range_term(where, t, sc->ctx, &r)) return false;
    if (r.col < 0) {
        size_t from, to;
        if (!colidx_rowid_span(t, r.lo, r.lo_strict, r.hi, r.hi_strict, &from, &to)) return false;
        sc->next = from;
        sc->end = to;
        plan_note(sc->ctx->db, "SEARCH %s USING INTEGER PRIMARY KEY (rowid%s)", sc->sl->src[0].name,
                  range_text(&r));
    } else if (colidx_range(t, r.col, r.lo, r.lo_strict, r.hi, r.hi_strict, &sc->ix, &sc->ix_n)) {
        sc->ix_key = colidx_key(t, r.col, &sc->ix_nkey);
        char ix[160];
        colidx_describe(t, r.col, ix, sizeof ix);
        plan_note(sc->ctx->db, "SEARCH %s USING %s (%s%s)", sc->sl->src[0].name, ix, t->cols[r.col].name,
                  range_text(&r));
    } else {
        return false;
    }
    sc->narrowed = true;
    sc->exact = range_exact(where, &r);
    return true;
}

bool scan_index_order(Scan *sc, int col) {
    if (sc->sl->n != 1 || sc->narrowed || col < 0) return false;
    Table *t = sc->sl->src[0].t;
    if (col == t->ipk || !colidx_range(t, col, NULL, false, NULL, false, &sc->ix, &sc->ix_n)) return false;
    sc->ix_key = colidx_key(t, col, &sc->ix_nkey);
    sc->narrowed = true;
    sc->order_col = col;
    return true;
}

void scan_reverse(Scan *sc) {
    if (!sc->ix) {
        sc->rev_lo = sc->narrowed ? sc->next : 0;
        sc->rev_hi = sc->narrowed ? sc->end : sc->sl->src[0].t->rows.len;
        sc->next = 0;
    }
    sc->reverse = true;
}

bool scan_sorted_by(Scan *sc, const int *cols, int n) {
    if (sc->sl->n != 1 || n < 1) return false;
    Table *t = sc->sl->src[0].t;
    int nkey = 0;
    const int *key = NULL;
    if (sc->ix) {
        if (!sc->ix_key) return false;
        key = sc->ix_key;
        nkey = sc->ix_nkey;
    } else if (!colidx_rowid_ordered(t)) {
        return false;
    }
    for (int i = 0; i < n; i++) {
        bool rowid = cols[i] == -1 || cols[i] == t->ipk;
        if (i < nkey ? cols[i] != key[i] : (i > nkey || !rowid)) return false;
    }
    return true;
}

static bool narrow_by_index(Scan *sc, Table *t, const Expr *where) {
    int col;
    Value key;
    const uint32_t *pos;
    size_t n;
    const Expr *term;
    if (!index_term(where, t, sc->ctx, &col, &key, &term) || !colidx_equal(t, col, key, &pos, &n)) return false;
    sc->ix = pos;
    sc->ix_n = n;
    sc->ix_key = colidx_key(t, col, &sc->ix_nkey);
    sc->narrowed = true;
    /* the rows compare equal to the converted key exactly when the term
     * is true (index_term), so a WHERE of just this term needs no test;
     * = NULL is never true, but NULL rows compare equal to a NULL key */
    sc->exact = where == term && key.type != VT_NULL;
    char ix[160];
    colidx_describe(t, col, ix, sizeof ix);
    plan_note(sc->ctx->db, "SEARCH %s USING %s (%s=?)", sc->sl->src[0].name, ix, t->cols[col].name);
    return true;
}

/* A `col IN (constants)` term of an AND chain on the rowid or an indexed
 * column. */
static const Expr *in_term(const Expr *w, const Table *t) {
    if (!w) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = in_term(w->a, t);
        return e ? e : in_term(w->b, t);
    }
    if (w->kind != EX_IN || w->negated || w->sub || w->nargs < 1 || w->coll) return NULL;
    const Expr *c = w->a;
    if (c->kind != EX_COLUMN || c->depth != 0) return NULL;
    if (!(c->col == -1 || c->col == t->ipk || (c->col >= 0 && colidx_covers(t, c->col)))) return NULL;
    for (int i = 0; i < w->nargs; i++)
        if (!w->args[i]->konst) return NULL;
    return w;
}

static int cmp_i64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

static int cmp_value(const void *a, const void *b) { return value_compare(*(const Value *)a, *(const Value *)b); }

/* `col IN (list)`: the positions of the rows whose key is in the list, in
 * key order with each key once (as SQLite walks a sorted IN list). List
 * values have no affinity of their own; the column's converts them, as in
 * eval_in. The WHERE still runs on every row found. */
static bool narrow_by_in(Scan *sc, Table *t, const Expr *where) {
    const Expr *w = in_term(where, t);
    if (!w) return false;
    EvalCtx *ctx = sc->ctx;
    bool rowid = w->a->col == -1 || w->a->col == t->ipk;
    if (rowid && !colidx_rowid_ordered(t)) return false;
    int n = 0;
    int64_t *ik = rowid ? arena_alloc(ctx->arena, (size_t)w->nargs * sizeof *ik) : NULL;
    Value *vk = rowid ? NULL : arena_alloc(ctx->arena, (size_t)w->nargs * sizeof *vk);
    for (int i = 0; i < w->nargs; i++) {
        Value v;
        DbError *saved = ctx->err, scratch = {0};
        ctx->err = &scratch;
        bool ok = eval_expr(ctx, w->args[i], &v);
        ctx->err = saved;
        if (!ok) return false; /* WHERE reports it */
        if (v.type == VT_NULL) continue; /* matches nothing */
        int aff = rowid ? AFF_INTEGER : w->a->aff;
        if (numeric_aff(aff)) v = apply_affinity(ctx->arena, v, AFF_NUMERIC);
        else if (aff == AFF_TEXT) v = apply_affinity(ctx->arena, v, AFF_TEXT);
        if (rowid) {
            if (v.type != VT_INT) return false;
            ik[n++] = v.u.i;
        } else {
            vk[n++] = v;
        }
    }
    size_t cap = 0, len = 0;
    uint32_t *pos = NULL;
    if (rowid) {
        qsort(ik, (size_t)n, sizeof *ik, cmp_i64);
        pos = arena_alloc(ctx->arena, ((size_t)n + 1) * sizeof *pos);
        for (int i = 0; i < n; i++) {
            if (i && ik[i] == ik[i - 1]) continue;
            size_t lo = 0, hi = t->rows.len;
            while (lo < hi) {
                size_t mid = (lo + hi) / 2;
                if (t->rows.items[mid]->rowid < ik[i]) lo = mid + 1;
                else hi = mid;
            }
            if (lo < t->rows.len && t->rows.items[lo]->rowid == ik[i]) pos[len++] = (uint32_t)lo;
        }
    } else {
        qsort(vk, (size_t)n, sizeof *vk, cmp_value);
        for (int i = 0; i < n; i++) {
            if (i && value_compare(vk[i], vk[i - 1]) == 0) continue;
            const uint32_t *run;
            size_t m;
            if (!colidx_equal(t, w->a->col, vk[i], &run, &m)) return false;
            if (len + m > cap) {
                size_t nc = (len + m) * 2 + 16;
                pos = arena_realloc(ctx->arena, pos, cap * sizeof *pos, nc * sizeof *pos);
                cap = nc;
            }
            if (m) memcpy(pos + len, run, m * sizeof *pos); /* pos is NULL until a key matches */
            len += m;
        }
        sc->ix_key = colidx_key(t, w->a->col, &sc->ix_nkey);
    }
    if (rowid) {
        plan_note(ctx->db, "SEARCH %s USING INTEGER PRIMARY KEY (rowid=?) FOR IN-LIST", sc->sl->src[0].name);
    } else {
        char ix[160];
        colidx_describe(t, w->a->col, ix, sizeof ix);
        plan_note(ctx->db, "SEARCH %s USING %s (%s=?) FOR IN-LIST", sc->sl->src[0].name, ix,
                  t->cols[w->a->col].name);
    }
    static const uint32_t none = 0;
    sc->ix = pos ? pos : &none;
    sc->ix_n = len;
    sc->narrowed = true;
    return true;
}

/* A `t MATCH constant` term of an AND chain on this fts5 table. */
static const Expr *match_term(const Expr *w, const Table *t) {
    if (!w) return NULL;
    if (w->kind == EX_BINARY && w->op == OP_AND) {
        const Expr *e = match_term(w->a, t);
        return e ? e : match_term(w->b, t);
    }
    if (w->kind != EX_MATCH || !w->fts || w->fts->t != t || !w->b || !w->b->konst) return NULL;
    return w;
}

/* `t MATCH q`: only the rows the posting index finds for q (a superset of
 * the matching rows, in row order); WHERE still tests each exactly. */
static bool narrow_by_match(Scan *sc, Table *t, const Expr *where) {
    const Expr *w = match_term(where, t);
    if (!w) return false;
    EvalCtx *ctx = sc->ctx;
    FtsIndex *ix = fts_index_get(t, ctx->arena);
    if (!ix) return false;
    Value q;
    DbError *saved = ctx->err, scratch = {0};
    ctx->err = &scratch;
    bool ok = eval_expr(ctx, w->b, &q);
    FqNode *tree = ok ? fts_match_query(ctx, w->fts, q) : NULL;
    ctx->err = saved;
    if (!tree) return false; /* WHERE reports it */
    /* `col MATCH q`: q's NOT must not drop rows whose other columns hold
     * its right side (the restricted tree is not exact: no subtraction) */
    if (w->fts->only_col >= 0) tree = fts_query_restrict(ctx->arena, tree, t->fts->ncols, w->fts->only_col);
    FtsCand c = fts_index_candidates(ix, tree, ctx->arena);
    if (c.all) return false;
    /* copied: a later statement step may rebuild the index */
    uint32_t *pos = arena_alloc_raw(ctx->arena, sizeof *pos * (c.n + 1));
    if (c.n) memcpy(pos, c.pos, sizeof *pos * c.n);
    sc->ix = pos;
    sc->ix_n = c.n;
    sc->narrowed = true;
    sc->match = w;
    plan_note(ctx->db, "SEARCH %s USING FTS5 POSTINGS (MATCH)", sc->sl->src[0].name);
    return true;
}

bool scan_rank_topk(Scan *sc, const Select *s, const ResultCol *rcs, const int *ref, int64_t k) {
    const Expr *w = sc->match;
    if (!w || !sc->ix || w != s->where || s->distinct || s->norder < 1 || k < 0) return true;
    const Expr *e = ref[0] >= 0 ? rcs[ref[0]].e : s->order[0].e;
    FtsMatchCache *fc = w->fts;
    if (e->kind != EX_FTS_AUX || !e->fts_slot || *e->fts_slot != fc || fc->and_prev) return true;
    if (e->fts_fn != FTS_FN_RANK && !(e->fts_fn == FTS_FN_BM25 && e->nargs == 1)) return true;
    EvalCtx *ctx = sc->ctx;
    Value q;
    if (!eval_expr(ctx, w->b, &q)) return false;
    const uint32_t *pos;
    size_t n;
    /* sc->ix: the candidates of this very MATCH (narrow_by_match) */
    if (!fts_match_topk(ctx, fc, q, sc->ix, sc->ix_n, (size_t)k, s->order[0].desc, true, &pos, &n)) {
        return ctx->err->code == NULL; /* unusable without an error: scan all candidates */
    }
    sc->ix = pos;
    sc->ix_n = n;
    plan_note(ctx->db, "TOP %lld BY %s FROM THE POSTINGS", (long long)k, e->fts_fn == FTS_FN_RANK ? "rank" : "bm25()");
    return true;
}

/* filter_scan columns: a full scan of a big table whose WHERE starts
 * with `column op number` terms walks only the rows those terms do not
 * reject (found in contiguous column copies when the scan starts, after
 * the other access decisions); WHERE still runs on each row. */
enum { CC_MIN_ROWS = 2048, CC_TERMS = 8 };

static void cc_prepare(Scan *sc, const Table *t, const Expr *where) {
    if (!where || t->rows.len < CC_MIN_ROWS || !colcache_on()) return;
    NumTerm *nt = arena_alloc(sc->ctx->arena, sizeof(NumTerm) * CC_TERMS);
    bool all;
    int n = colcache_terms(sc->ctx, where, t, nt, CC_TERMS, &all);
    if (n > 0) {
        sc->cc_terms = nt;
        sc->cc_n = n;
    }
}

/* Blocks keep an early stop (LIMIT without ORDER BY) cheap. */
enum { CC_BLOCK = 4096 };

static void cc_apply(Scan *sc, Table *t) {
    size_t n = t->rows.len;
    if (n < CC_MIN_ROWS || n >= CC_UNDECIDED) return;
    sc->cc_buf = arena_alloc_raw(sc->ctx->arena, sizeof(uint32_t) * CC_BLOCK);
    sc->cc_on = true;
    sc->cc_lo = sc->cc_bn = sc->cc_bi = 0;
}

/* The next row position of a cc scan, or SIZE_MAX at the end (or when
 * the copies cannot be read: then the rest is scanned row by row). */
static size_t cc_next(Scan *sc, Table *t) {
    while (sc->cc_bi >= sc->cc_bn) {
        size_t n = t->rows.len;
        if (sc->cc_lo >= n) return SIZE_MAX;
        size_t hi = n - sc->cc_lo > CC_BLOCK ? sc->cc_lo + CC_BLOCK : n;
        size_t m = n < CC_UNDECIDED ? colcache_filter(t, sc->cc_terms, sc->cc_n, sc->cc_lo, hi, true, sc->cc_buf)
                                    : (size_t)-1;
        if (m == (size_t)-1) { /* fall back: the remaining rows one by one */
            sc->cc_on = false;
            sc->next = sc->cc_lo;
            return sc->next < n ? sc->next++ : SIZE_MAX;
        }
        for (size_t i = 0; i < m; i++) sc->cc_buf[i] &= ~CC_UNDECIDED;
        sc->cc_lo = hi;
        sc->cc_bn = m;
        sc->cc_bi = 0;
    }
    return sc->cc_buf[sc->cc_bi++];
}

void scan_narrow(Scan *sc, const Expr *where) {
    if (sc->done) return;
    if (sc->sl->n > 1) {
        access_plan_order(sc, where);
        access_plan_join(sc, where);
        access_plan_semi(sc, where);
    }
    if (sc->sl->n != 1) return;
    Table *t = sc->sl->src[0].t;
    int64_t key;
    if (t->fts && narrow_by_match(sc, t, where)) return;
    if (t->rows.len == 0 || t->gen) return; /* (a recursive CTE whose rows come on demand: plain scan) */
    if (!rowid_term(where, t, sc->ctx, &key)) {
        if (!narrow_by_index(sc, t, where) && !narrow_by_in(sc, t, where)) narrow_by_range(sc, t, where);
        if (!sc->ix && !sc->narrowed) cc_prepare(sc, t, where);
        return;
    }
    size_t lo = 0, hi = t->rows.len;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if (t->rows.items[mid]->rowid < key) lo = mid + 1;
        else hi = mid;
    }
    bool hit = lo < t->rows.len && t->rows.items[lo]->rowid == key;
    /* a hit is the only row with that rowid even if the rows are not in
     * order; a miss proves absence only if they are */
    if (!hit && !colidx_rowid_ordered(t)) return; /* full scan */
    sc->next = lo;
    sc->end = hit ? lo + 1 : lo;
    sc->narrowed = true;
    plan_note(sc->ctx->db, "SEARCH %s USING INTEGER PRIMARY KEY (rowid=?)", sc->sl->src[0].name);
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
    *ok = true;
    if (sc->done) return false;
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
            if (sc->cc_n && !sc->ix && !sc->narrowed && !sc->reverse && !sc->covering) cc_apply(sc, t);
        }
        size_t i = sc->next;
        if (sc->cc_on) {
            i = cc_next(sc, t);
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
            sc->done = true;
            return false;
        }
        sc->next++;
        sc->cur = i;
        const Row *r = t->rows.items[i];
        sc->ctx->row = r->vals;
        sc->ctx->rowid = r->rowid;
        return true;
    }
    if (!scan_next_join(sc, ok)) {
        sc->done = true;
        return false;
    }
    return true;
}
