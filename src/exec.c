#include "exec.h"
#include "aggregate.h"
#include "cacheset.h"
#include "cold.h"
#include "cold_write.h"
#include "colindex.h"
#include "fts.h"
#include "embed.h"
#include "astwalk.h"
#include "exec_int.h"
#include "hub.h"
#include "func_more.h"
#include "func_json.h"
#include "fts_index.h"
#include "parser.h"
#include "prep.h"
#include "pragma.h"
#include "reader.h"
#include "rows.h"
#include "store.h"
#include "methods.h"
#include "vcache.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Db *db_open(const char *path, char *errbuf, size_t errlen) {
    Db *db = xcalloc(1, sizeof(Db));
    db->path = path ? xstrndup(path, strlen(path)) : NULL;
    catalog_init(&db->catalog);
    hm_init(&db->vindexes, true);
    arena_init(&db->stmt_arena, 64 * 1024);
    branch_init(db);
    if (path && !store_open(db, errbuf, errlen)) {
        db_close(db);
        return NULL;
    }
    return db;
}

Db *db_open_failed(const char *why) {
    char none[1];
    Db *db = db_open(NULL, none, sizeof none);
    if (!db) return NULL;
    db->open_error = xstrndup(why, strlen(why)); /* (names the file) */
    return db;
}

void plan_note(Db *db, const char *fmt, ...) {
    if (!db || !db->plan) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    for (size_t i = 0; i < db->plan->len; i++) {
        if (strcmp(db->plan->items[i], buf) == 0) return; /* a subquery run again */
    }
    vec_push(db->plan, arena_strndup(&db->stmt_arena, buf, strlen(buf)));
}

/* EXPLAIN QUERY PLAN: a SELECT runs with its rows thrown away while the
 * access paths it takes are noted; the answer is SQLite's shape (id,
 * parent, notused, detail). Other statements are not run. */
static bool exec_explain(Db *db, Stmt *st, Output *out, DbError *err) {
    VEC(const char *) plan = {0};
    bool ok = true;
    if (st->kind == ST_SELECT) {
        Output scratch;
        out_init(&scratch, NULL, true);
        db->plan = (void *)&plan;
        ok = exec_select(db, st->select, &scratch, err);
        db->plan = NULL;
        out_free(&scratch);
    } else {
        vec_push(&plan, "only SELECT statements are planned; this one was not run");
    }
    if (ok) {
        static const char *const names[] = {"id", "parent", "notused", "detail"};
        out_begin_rows(out, 4, names);
        for (size_t i = 0; i < plan.len; i++) {
            Value row[4] = {v_int((int64_t)i + 2), v_int(0), v_int(0),
                            v_text(plan.items[i], (uint32_t)strlen(plan.items[i]))};
            out_row(out, row);
        }
        out_end_rows(out);
    }
    vec_free(&plan);
    return ok;
}

/* Statement end: tables whose rows left rowid order get it back. */
static void sort_tables(Db *db) {
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) table_sort_rows(e->value);
}

/* Does the expression tree read no table (no subquery)? */
static bool expr_table_free(const Expr *e) {
    if (!e) return true;
    if (e->sub || e->kind == EX_SUBQUERY || e->kind == EX_EXISTS) return false;
    if (!expr_table_free(e->a) || !expr_table_free(e->b) || !expr_table_free(e->c)) return false;
    for (int i = 0; i < e->nargs; i++) {
        if (!expr_table_free(e->args[i])) return false;
    }
    return !e->win; /* (a window needs rows anyway) */
}

/* A SELECT that reads no table at all (no FROM, CTE or subquery anywhere,
 * e.g. SELECT embed('…')): it can run before the file's tables are read. */
static bool select_table_free(const Select *s) {
    for (; s; s = s->next) {
        if (s->nfrom || s->nctes || s->compound || s->ngroup || s->having || s->nwin) return false;
        for (int i = 0; i < s->ncols; i++) {
            if (!expr_table_free(s->cols[i].e)) return false;
        }
        for (int i = 0; i < s->norder; i++) {
            if (!expr_table_free(s->order[i].e)) return false;
        }
        for (int r = 0; r < s->nvalues; r++) {
            for (int c = 0; c < s->values_len; c++) {
                if (!expr_table_free(s->values[r][c])) return false;
            }
        }
        if (!expr_table_free(s->where) || !expr_table_free(s->limit) || !expr_table_free(s->offset)) return false;
    }
    return true;
}

/* In the AND chain w: `col = integer` (either side) on the FROM table. */
static bool point_key(const Expr *w, const FromItem *f, const char **col, int64_t *key) {
    if (!w) return false;
    if (w->kind == EX_BINARY && w->op == OP_AND) return point_key(w->a, f, col, key) || point_key(w->b, f, col, key);
    if (w->kind != EX_BINARY || w->op != OP_EQ) return false;
    for (int side = 0; side < 2; side++) {
        const Expr *c = side ? w->b : w->a, *k = side ? w->a : w->b;
        if (c->kind != EX_COLUMN || k->kind != EX_LITERAL || k->lit.type != VT_INT) continue;
        const char *q = c->table, *as = f->alias ? f->alias : f->name;
        if (q && ascii_casecmp_n(q, strlen(q), as, strlen(as)) != 0) continue;
        *col = c->name;
        *key = k->lit.u.i;
        return true;
    }
    return false;
}

/* SELECT … FROM t WHERE <rowid or INTEGER PRIMARY KEY> = integer [AND …]
 * on a table whose rows are not in memory: answered from that one row
 * (store_point: one B-tree descent) instead of reading the whole table
 * first, as SQLite reads only the pages it needs. WHERE still runs on the
 * row. A table looked up often is read after all: a descent costs about
 * as much as reading a dozen rows in passing. */
static bool point_select(Db *db, Stmt *st, Output *out, DbError *err, bool *ok) {
    if (st->kind != ST_SELECT || st->explain || st->nctes || !db->pager) return false;
    Select *s = st->select;
    if (s->next || s->compound || s->nctes || s->nfrom != 1 || s->ngroup || s->having || s->nwin || s->nvalues) {
        return false;
    }
    const FromItem *f = &s->from[0];
    if (f->is_func || f->sub || !f->name) return false;
    Table *t = catalog_find(&db->catalog, f->name);
    if (!t || !__atomic_load_n(&t->cold, __ATOMIC_RELAXED) || t->fts || t->view_sql) return false;
    for (int i = 0; i < s->ncols; i++) {
        if (!expr_table_free(s->cols[i].e)) return false;
    }
    for (int i = 0; i < s->norder; i++) {
        if (!expr_table_free(s->order[i].e)) return false;
    }
    if (!expr_table_free(s->where) || !expr_table_free(s->limit) || !expr_table_free(s->offset)) return false;
    const char *col;
    int64_t key;
    if (!point_key(s->where, f, &col, &key)) return false;
    int c = table_find_column(t, col);
    if (!((c >= 0 && c == t->ipk) || (c < 0 && is_rowid_name(col)))) return false;
    if (!cold_charge(t, 16)) return false;
    Table *one = store_point(db, t, key);
    if (!one) {
        *ok = false;
        return true;
    }
    catalog_put(&db->catalog, one);
    *ok = exec_select(db, s, out, err);
    catalog_put(&db->catalog, t);
    if (!*ok && !err->set) db_error(err, "internal_error", st->off, "statement failed");
    return true;
}

void db_idle(Db *db) { store_idle(db); }

void db_close(Db *db) {
    if (!db) return;
    bool shared = db->hub != NULL; /* (the models stay for the other sessions) */
    txn_end(db, false); /* input ended inside a transaction */
    vec_free(&db->savepoints);
    json_free_marks();
    store_close(db);
    vindex_free_all(db);
    vec_free(&db->temps);
    vec_free(&db->ctes);
    catalog_free(&db->catalog);
    if (db->point) table_free(db->point);
    cold_free(db);
    branch_free_all(db);
    arena_free(&db->stmt_arena);
    free(db->path);
    free(db->open_error);
    free(db);
    if (!shared) embed_shutdown();
}

static bool single_source(Db *db, const char *name, uint32_t off, SourceList *sl, Source *src, DbError *err);

/* SQLite checks CHECK and generated-column expressions when the table is
 * created (unknown columns and functions; DEFAULTs only when used): parse
 * and bind each against the new table, errors at their place in the
 * statement. */
static bool expr_text_ok(Db *db, const SourceList *sl, const char *text, uint32_t at, DbError *err) {
    Expr *e = parse_expression(&db->stmt_arena, text, strlen(text), err);
    if (e && bind_expr(e, sl, err) && agg_check_where(e, err)) return true;
    err->off += at;
    return false;
}

static bool create_exprs_ok(Db *db, Table *t, const CreateTable *c, DbError *err) {
    SourceList sl;
    Source src;
    if (!single_source(db, t->name, c->name_off, &sl, &src, err)) return false;
    for (int i = 0; i < c->nchecks; i++) {
        if (!expr_text_ok(db, &sl, c->checks[i], c->check_offs[i], err)) return false;
    }
    for (int i = 0; i < c->ncols; i++) {
        const ColumnDef *cd = &c->cols[i];
        if (cd->gen_sql && !expr_text_ok(db, &sl, cd->gen_sql, cd->gen_expr_off, err)) return false;
    }
    return true;
}

/* CREATE TABLE name AS query: the table takes the result columns (names
 * made unique with ":1", ":2"…, declared types from their affinity as
 * SQLite: INT, REAL, TEXT, NUM or none) and then the rows. */
typedef struct CtasSink {
    Db *db;
    const CreateTable *c;
    Table *t;
    long long rows;
} CtasSink;

static bool ctas_begin(RowSink *k, int ncols, const char *const *names) {
    CtasSink *cs = k->ud;
    cs->t = catalog_create(&cs->db->catalog, cs->c->name);
    txn_mark_new(cs->db, cs->t);
    for (int i = 0; i < ncols; i++) {
        const char *name = names[i];
        for (int n = 1;; n++) {
            bool taken = false;
            for (int j = 0; j < i && !taken; j++) {
                const char *o = cs->t->cols[j].name;
                taken = ascii_casecmp_n(o, strlen(o), name, strlen(name)) == 0;
            }
            if (!taken) break;
            char buf[32];
            int bn = snprintf(buf, sizeof buf, ":%d", n);
            size_t nl = strlen(names[i]);
            char *nm = arena_alloc_raw(&cs->db->stmt_arena, nl + (size_t)bn + 1);
            memcpy(nm, names[i], nl);
            memcpy(nm + nl, buf, (size_t)bn + 1);
            name = nm;
        }
        int aff = k->aff ? k->aff[i] : -1;
        const char *type = aff == AFF_INTEGER ? "INT" : aff == AFF_REAL ? "REAL" : aff == AFF_TEXT ? "TEXT"
                         : aff == AFF_NUMERIC ? "NUM" : "";
        table_add_column(cs->t, name, type);
    }
    return true;
}

static bool ctas_row(RowSink *k, const Value *vals) {
    CtasSink *cs = k->ud;
    Table *t = cs->t;
    Value *v = arena_alloc(&cs->db->stmt_arena, sizeof(Value) * ((size_t)t->ncols + 1));
    for (int i = 0; i < t->ncols; i++) v[i] = apply_affinity(&cs->db->stmt_arena, vals[i], t->cols[i].aff);
    table_insert(t, v);
    cs->rows++;
    return true;
}

static bool exec_create_table(Db *db, CreateTable *c, Output *out, DbError *err) {
    if (catalog_find(&db->catalog, c->name)) {
        if (c->if_not_exists) {
            out_changes(out, 0);
            return true;
        }
        return db_error(err, "table_exists", c->name_off, "table %s already exists", c->name);
    }
    if (c->as_query) {
        CtasSink cs = {db, c, NULL, 0};
        RowSink sink = {ctas_begin, ctas_row, &cs, err, NULL};
        if (!run_select(db, c->as_query, &sink, err, NULL)) {
            if (cs.t) catalog_drop(&db->catalog, c->name);
            return false;
        }
        out_changes(out, cs.rows);
        return true;
    }
    for (int i = 0; i < c->ncols; i++) {
        for (int j = 0; j < i; j++) {
            const char *x = c->cols[i].name, *y = c->cols[j].name;
            if (ascii_casecmp_n(x, strlen(x), y, strlen(y)) == 0) {
                return db_error(err, "syntax_error", c->name_off, "duplicate column name: %s", x);
            }
        }
    }
    Table *t = catalog_create(&db->catalog, c->name);
    txn_mark_new(db, t);
    if (c->module) {
        if (!fts_table_create(t, c, false, err)) {
            catalog_drop(&db->catalog, c->name);
            return false;
        }
        out_changes(out, 0);
        return true;
    }
    for (int i = 0; i < c->ncols; i++) {
        table_add_column(t, c->cols[i].name, c->cols[i].type);
        t->cols[i].coll = c->cols[i].coll;
    }
    if (!table_set_constraints(t, c, err) || !create_exprs_ok(db, t, c, err)) {
        catalog_drop(&db->catalog, c->name);
        return false;
    }
    out_changes(out, 0);
    return true;
}

static bool exec_drop_table(Db *db, DropTable *d, Output *out, DbError *err) {
    const Table *dv = catalog_find(&db->catalog, d->name);
    if (dv && dv->view_sql) {
        db_error(err, "syntax_error", d->name_off, "use DROP VIEW to delete view %s", d->name);
        db_error_hint(err, "%s is a view, not a table", d->name);
        return false;
    }
    if (!catalog_find(&db->catalog, d->name)) {
        if (d->if_exists) {
            out_changes(out, 0);
            return true;
        }
        db_error(err, "no_such_table", d->name_off, "no such table: %s", d->name);
        table_list_hint(db, err, d->name);
        return false;
    }
    drop_table_indexes(db, d->name);
    txn_drop_table(db, catalog_find(&db->catalog, d->name));
    out_changes(out, 0);
    return true;
}

/* Converts a value for storing in column c: affinity, and JSON text to
 * vectors (with a dimension check) for VECTOR(n) columns. Its errors are
 * found while running: they point to the start of the statement (SPEC
 * stage 9), whatever off says. */
static bool convert_for_column(Arena *a, const Column *c, Value v, Value *out, DbError *err,
                               uint32_t off) {
    (void)off;
    off = ERR_AT_STATEMENT;
    if (c->vec_dims > 0 && v.type == VT_TEXT) {
        if (!vector_from_json(a, v.u.s, v.n, &v, err, off)) return false;
    }
    if (c->vec_dims > 0 && v.type == VT_VECTOR && (int)v.n != c->vec_dims) {
        db_error(err, "vector_dimension_mismatch", off, "column %s expects %d dimensions, got %u",
                 c->name, c->vec_dims, v.n);
        db_error_hint(err, "expected %d dimensions, got %u", c->vec_dims, v.n);
        return false;
    }
    *out = apply_affinity(a, v, c->aff);
    return true;
}

/* Rows to insert, built completely before any is stored, so a failing
 * row stores nothing. */
typedef struct InsertBuf {
    Arena *a;
    Table *t;
    const Insert *ins;
    const int *target; /* value i goes to column target[i] */
    int ntarget;
    uint32_t off;      /* error position */
    VEC(Value *) rows;
    VEC(Value *) given; /* with an upsert: each row's values as given, per target
                           (excluded.* reads them without column affinity, as SQLite) */
} InsertBuf;

static void keep_given(InsertBuf *b, const Value *src) {
    if (!b->ins->nups) return;
    Value *g = arena_alloc(b->a, sizeof(Value) * (size_t)(b->ntarget + 1));
    for (int i = 0; i < b->ntarget; i++) g[i] = value_copy(b->a, src[i]);
    vec_push(&b->given, g);
}

static bool count_error(InsertBuf *b, int nvals, DbError *err) {
    if (b->ins->cols) {
        return db_error(err, "syntax_error", b->off, "%d values for %d columns", nvals, b->ntarget);
    }
    return db_error(err, "syntax_error", b->off, "table %s has %d columns but %d values were supplied",
                    b->t->name, b->ntarget, nvals);
}

static bool insert_sink_begin(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    InsertBuf *b = k->ud;
    if (ncols != b->ntarget) return count_error(b, ncols, k->err);
    return true;
}

/* Value v for target i of the INSERT into vals: target t->ncols is the
 * rowid (integer affinity; checked in cons_check). */
static bool convert_target(InsertBuf *b, int i, Value v, Value *vals, DbError *err, uint32_t off) {
    int c = b->target[i];
    if (c == b->t->ncols) {
        vals[c] = apply_affinity(b->a, v, AFF_INTEGER);
        return true;
    }
    return convert_for_column(b->a, &b->t->cols[c], v, &vals[c], err, off);
}

static bool insert_sink_row(RowSink *k, const Value *src) {
    InsertBuf *b = k->ud;
    Value *vals = arena_alloc(b->a, sizeof(Value) * (size_t)(b->t->ncols + 1));
    for (int i = 0; i < b->ntarget; i++) {
        if (!convert_target(b, i, src[i], vals, k->err, b->off)) return false;
    }
    vec_push(&b->rows, vals);
    keep_given(b, src);
    return true;
}

/* A constraint violation (what OR FAIL / OR ROLLBACK apply to; not a
 * datatype mismatch). */
static bool is_constraint_error(const DbError *err) {
    return err->set && strstr(err->message, "constraint failed") != NULL;
}

static bool insert_values(Db *db, InsertBuf *b, DbError *err) {
    const Insert *ins = b->ins;
    if (ins->row_len != b->ntarget) return count_error(b, ins->row_len, err);
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, NULL, err); /* no columns in scope; subqueries allowed */
    ctx.arena = b->a;
    /* every row bound before any runs (as SQLite: a later row's unknown
     * function or column is reported before an earlier row's overflow),
     * then the embed() texts of all rows computed together */
    int nexpr = 0;
    for (int r = 0; r < ins->nrows; r++) {
        if (ins->lits && ins->lits[r]) continue;
        for (int i = 0; i < b->ntarget; i++) {
            if (!bind_expr(ins->rows[r][i], NULL, err)) return false;
        }
        nexpr++;
    }
    if (nexpr >= 2) {
        EmbedBatch eb = {0};
        for (int r = 0; r < ins->nrows; r++) {
            if (ins->lits && ins->lits[r]) continue;
            for (int i = 0; i < b->ntarget; i++) embed_batch_add(&eb, &ctx, ins->rows[r][i]);
        }
        embed_batch_run(&eb);
        embed_batch_free(&eb);
    }
    for (int r = 0; r < ins->nrows; r++) {
        Value *vals = arena_alloc(b->a, sizeof(Value) * (size_t)(b->t->ncols + 1));
        if (ins->lits && ins->lits[r]) { /* plain literals (parse_insert) */
            for (int i = 0; i < b->ntarget; i++) {
                if (!convert_target(b, i, ins->lits[r][i], vals, err, b->off)) return false;
            }
            vec_push(&b->rows, vals);
            keep_given(b, ins->lits[r]);
            continue;
        }
        Value *given = ins->nups ? arena_alloc(b->a, sizeof(Value) * (size_t)(b->ntarget + 1)) : NULL;
        for (int i = 0; i < b->ntarget; i++) {
            Expr *e = ins->rows[r][i];
            Value v;
            if (!eval_expr(&ctx, e, &v)) return false;
            if (given) given[i] = v;
            if (!convert_target(b, i, v, vals, err, e->off)) return false;
        }
        vec_push(&b->rows, vals);
        if (given) keep_given(b, given);
    }
    return true;
}

static bool single_source(Db *db, const char *name, uint32_t off, SourceList *sl, Source *src,
                          DbError *err);

/* DEFAULT values for the columns the INSERT leaves out, then the
 * constraint checks; stores the rows only if all pass. */
/* Defaults and generated columns of every row of b. */
static bool insert_fill(InsertBuf *b, Cons *csp, DbError *err) {
    Cons *cs = csp;
    Table *t = b->t;
    for (int i = 0; i < b->ntarget; i++) cs->rowid_given |= b->target[i] == t->ncols;
    bool *given = arena_alloc(b->a, (size_t)t->ncols + 1);
    for (int i = 0; i < b->ntarget; i++) given[b->target[i]] = true;
    for (int c = 0; c < t->ncols; c++) {
        if (given[c] || !cs->defaults[c]) continue;
        for (size_t r = 0; r < b->rows.len; r++) {
            Value v;
            if (!cons_default(cs, c, &v)) return false;
            if (!convert_for_column(b->a, &t->cols[c], v, &b->rows.items[r][c], err, b->off)) return false;
        }
    }
    for (int c = 0; c < t->ncols; c++) {
        if (!cs->gens[c]) continue;
        if (b->rows.len && !cons_model_ok(t, c, b->off, err)) return false;
        cons_embed_prefetch(cs, c, b->rows.items, NULL, b->rows.len);
        for (size_t r = 0; r < b->rows.len; r++) {
            Value v, *row = b->rows.items[r];
            int64_t rowid = t->ipk >= 0 && row[t->ipk].type == VT_INT ? row[t->ipk].u.i : 0;
            if (!cons_generated(cs, c, row, rowid, &v)) return false;
            if (!convert_for_column(b->a, &t->cols[c], v, &row[c], err, b->off)) return false;
        }
    }
    return true;
}

static bool insert_store(Db *db, InsertBuf *b, Output *out, DbError *err) {
    Table *t = b->t;
    SourceList sl;
    Source src;
    Cons cs;
    if (!single_source(db, t->name, b->off, &sl, &src, err)) return false;
    if (!cons_prepare(db, t, &sl, &cs, err)) return false;
    if (!insert_fill(b, &cs, err)) return false;
    size_t n = b->rows.len;
    int rowid_col = t->ipk >= 0 ? t->ipk : cs.rowid_given ? t->ncols : -1;
    if (!cold_insert_rows(db, t, b->rows.items, n, rowid_col, err)) return false;
    int64_t *rowids = arena_alloc(b->a, sizeof(int64_t) * (n + 1));
    bool *skip = arena_alloc(b->a, n + 1);
    bool *gone = arena_alloc(b->a, t->rows.len + 1);
    if (!cons_check(&cs, b->rows.items, rowids, n, gone, skip, b->ins->conflict, true, false, b->off, err)) {
        if (b->ins->conflict == OC_FAIL && is_constraint_error(err)) { /* the rows before the failing one stay */
            for (size_t r = 0; r < cs.done_rows && r < n; r++) table_insert_rowid(t, b->rows.items[r], rowids[r]);
            if (cs.done_rows && t->fts) fts_index_get(t, &db->stmt_arena);
            db->partial |= cs.done_rows > 0;
        }
        return false;
    }
    if (b->ins->conflict == OC_REPLACE) {
        /* rows replaced by OR REPLACE go first */
        size_t o = 0;
        rows_writable(t);
        for (size_t r = 0; r < t->rows.len; r++) {
            Row *row = t->rows.items[r];
            if (gone[r]) {
                table_log(t, row->rowid);
                rows_gone(t, row);
                continue;
            }
            t->rows.items[o++] = row;
        }
        t->rows.len = o;
        table_touch_ordered(t);
        table_reset_last_rowid(t);
    }
    /* changes = rows inserted, also new rows a later one replaced */
    long long changes = b->ins->conflict == OC_REPLACE ? (long long)n : 0;
    for (size_t r = 0; r < n; r++) {
        if (skip[r]) continue;
        table_insert_rowid(t, b->rows.items[r], rowids[r]);
        ret_add(db, t->rows.items[t->rows.len - 1]);
        if (b->ins->conflict != OC_REPLACE) changes++;
    }
    /* keyword index: new rows are indexed now, not at the next query */
    if (t->fts) fts_index_get(t, &db->stmt_arena);
    out_changes(out, changes);
    return true;
}

static bool exec_update(Db *db, Update *u, uint32_t stmt_off, Output *out, DbError *err);

/* INSERT … ON CONFLICT: row by row, each sees the rows before it: a row
 * that conflicts (on a clause's target, tried in order) is skipped (DO
 * NOTHING) or turns into an UPDATE of the row it meets (DO UPDATE, with
 * excluded.*); the others are inserted. All or nothing (a savepoint). */
static bool insert_upsert(Db *db, InsertBuf *b, Output *out, DbError *err) {
    const Insert *ins = b->ins;
    Arena *a = b->a;
    const char *tname = b->t->name;
    txn_stmt_begin(db);
    long long changes = 0;
    bool ok = true;
    for (size_t r = 0; r < b->rows.len && ok; r++) {
        Table *t = table_for_write(db, db_table(db, tname));
        /* the row as it would be stored (defaults, generated columns) */
        InsertBuf one = *b;
        one.t = t;
        memset(&one.rows, 0, sizeof one.rows);
        Value *raw = b->rows.items[r];
        Value *full = arena_alloc_raw(a, sizeof(Value) * (size_t)(t->ncols + 1));
        memcpy(full, raw, sizeof(Value) * (size_t)(t->ncols + 1));
        vec_push(&one.rows, full);
        SourceList sl;
        Source src;
        Cons cs;
        ok = single_source(db, tname, b->off, &sl, &src, err) && cons_prepare(db, t, &sl, &cs, err) &&
             insert_fill(&one, &cs, err);
        bool rowid_known = false;
        int64_t rowid = 0;
        for (int i = 0; ok && i < b->ntarget; i++) {
            int c = b->target[i];
            Value v = c == t->ncols ? raw[t->ncols] : full[c];
            if ((c == t->ncols || c == t->ipk) && v.type == VT_INT) {
                rowid_known = true;
                rowid = v.u.i;
            }
        }
        Row *hit = NULL;
        const Upsert *u = NULL;
        for (int k = 0; ok && k < ins->nups && !hit; k++) {
            u = &ins->ups[k];
            ok = upsert_find(db, t, u, full, rowid_known, rowid, &hit, err);
        }
        vec_free(&one.rows);
        if (!ok) break;
        if (!hit) { /* no conflict: an ordinary insert of the raw row */
            InsertBuf ib = *b;
            ib.t = t;
            memset(&ib.rows, 0, sizeof ib.rows);
            vec_push(&ib.rows, raw);
            Output scratch;
            out_init(&scratch, NULL, true);
            ok = insert_store(db, &ib, &scratch, err);
            changes += scratch.changes;
            out_free(&scratch);
            vec_free(&ib.rows);
            continue;
        }
        if (!u->do_update) continue; /* DO NOTHING */
        Value *nv = arena_alloc(a, sizeof(Value) * (size_t)(u->n + 1));
        bool apply;
        /* excluded.*: SQLite checks the rowid before it applies column
         * affinity, so a rowid conflict shows the values as given (the
         * rowid as an integer); a key conflict shows them converted */
        bool via_rowid = rowid_known && hit->rowid == rowid;
        if (via_rowid && u->ntarget) {
            int c0 = table_find_column(t, u->target[0]);
            via_rowid = u->ntarget == 1 && ((c0 >= 0 && c0 == t->ipk) || (c0 < 0 && is_rowid_name(u->target[0])));
        }
        Value *excl = full;
        if (via_rowid && r < b->given.len) {
            excl = arena_alloc_raw(a, sizeof(Value) * (size_t)(t->ncols + 1));
            memcpy(excl, full, sizeof(Value) * (size_t)(t->ncols + 1));
            for (int i = 0; i < b->ntarget; i++) {
                int c = b->target[i];
                if (c != t->ncols && c != t->ipk) excl[c] = b->given.items[r][i];
            }
        }
        ok = upsert_values(db, t, u, hit, excl, rowid_known ? rowid : 0, nv, &apply, err);
        if (!ok || !apply) continue;
        /* UPDATE t SET cols = values WHERE rowid = the row's */
        Update up = {0};
        up.conflict = OC_ABORT;
        up.table = tname;
        up.table_off = b->off;
        up.cols = u->cols;
        up.col_offs = u->col_offs;
        up.n = u->n;
        up.exprs = arena_alloc(a, sizeof(Expr *) * (size_t)(u->n + 1));
        for (int i = 0; i < u->n; i++) {
            Expr *e = arena_alloc(a, sizeof(Expr));
            e->kind = EX_LITERAL;
            e->lit = nv[i];
            e->off = u->exprs[i]->off;
            up.exprs[i] = e;
        }
        Expr *rid = arena_alloc(a, sizeof(Expr)), *key = arena_alloc(a, sizeof(Expr)), *eq = arena_alloc(a, sizeof(Expr));
        rid->kind = EX_COLUMN;
        rid->name = "_rowid_";
        rid->off = b->off;
        key->kind = EX_LITERAL;
        key->lit = v_int(hit->rowid);
        eq->kind = EX_BINARY;
        eq->op = OP_EQ;
        eq->a = rid;
        eq->b = key;
        up.where = eq;
        Output scratch;
        out_init(&scratch, NULL, true);
        ok = exec_update(db, &up, b->off, &scratch, err);
        changes += scratch.changes;
        out_free(&scratch);
    }
    txn_stmt_end(db, ok);
    if (ok) out_changes(out, changes);
    return ok;
}

/* A bulk load (16384+ rows, or an eighth of a table that big) also
 * codes the int8 copy of its vector columns (vector_scan sq8, cosine)
 * right away, as part of storing the vectors: exact searches then start
 * from it instead of the first one coding every row (vcache.h). */
static void bulk_code(Table *t, size_t added) {
    size_t n = t->rows.len;
    if (n < 16384 || (added < 16384 && added * 8 < n)) return;
    if (strcmp(default_method("vector_scan"), "sq8") != 0) return;
    for (int c = 0; c < t->ncols; c++) {
        if (t->cols[c].vec_dims > 0) vcache_get(t, c, false);
    }
}

static bool exec_insert(Db *db, Stmt *st, Output *out, DbError *err) {
    Insert *ins = st->insert;
    Arena *a = &db->stmt_arena;
    Table *t = db_table(db, ins->table);
    if (!t) {
        db_error(err, "no_such_table", ins->table_off, "no such table: %s", ins->table);
        table_list_hint(db, err, ins->table);
        return false;
    }
    if (t->view_sql) return view_write_error(t, ins->table_off, err);
    t = table_for_write(db, t);
    /* without a column list: every column except the generated ones */
    int ntarget = 0;
    if (ins->cols) ntarget = ins->ncols;
    else for (int c = 0; c < t->ncols; c++) ntarget += !t->cols[c].gen_sql;
    int *target = arena_alloc(a, sizeof(int) * (size_t)(ntarget + 1));
    for (int i = 0, c = 0; i < ntarget; i++) {
        if (!ins->cols) {
            while (t->cols[c].gen_sql) c++;
            target[i] = c++;
            continue;
        }
        target[i] = table_find_column(t, ins->cols[i]);
        if (target[i] < 0 && is_rowid_name(ins->cols[i])) {
            target[i] = t->ipk >= 0 ? t->ipk : t->ncols; /* named twice: the last value wins */
            if (target[i] == t->ncols) continue;
        }
        if (target[i] < 0) {
            db_error(err, "no_such_column", ins->col_offs[i], "table %s has no column named %s",
                     t->name, ins->cols[i]);
            column_list_hint(err, t, ins->cols[i]);
            return false;
        }
        if (t->cols[target[i]].gen_sql) return generated_write_error(t, target[i], ins->col_offs[i], err);
    }
    InsertBuf b = {.a = a, .t = t, .ins = ins, .target = target, .ntarget = ntarget, .off = st->off};
    bool ok;
    if (ins->select) {
        b.off = ins->select_off;
        RowSink sink = {insert_sink_begin, insert_sink_row, &b, err, NULL};
        ok = run_select(db, ins->select, &sink, err, NULL);
    } else {
        ok = insert_values(db, &b, err);
    }
    if (ok) {
        b.off = st->off;
        ok = ins->nups ? insert_upsert(db, &b, out, err) : insert_store(db, &b, out, err);
    }
    if (ok && !ins->nups) bulk_code(t, b.rows.len);
    vec_free(&b.rows);
    vec_free(&b.given);
    return ok;
}

/* The one-table SourceList of UPDATE and DELETE. */
static bool single_source(Db *db, const char *name, uint32_t off, SourceList *sl, Source *src,
                          DbError *err) {
    Table *t = db_table(db, name);
    if (!t) {
        db_error(err, "no_such_table", off, "no such table: %s", name);
        table_list_hint(db, err, name);
        return false;
    }
    if (t->view_sql) return view_write_error(t, off, err);
    t = table_for_write(db, t);
    memset(src, 0, sizeof *src);
    src->t = t;
    src->name = t->name;
    sl->src = src;
    sl->n = 1;
    sl->width = t->ncols + 1;
    return true;
}

/* Evaluates WHERE for the rows the scan's access path finds (rowid,
 * column index, ranges; else all rows); marks matches in sel (arena
 * array, by row position). */
/* The rows WHERE keeps: sel[position], and with order (room for every
 * row) their positions in the order the scan met them (an index's order
 * when one narrows it: SQLite updates rows in its plan's order). */
static bool match_rows(EvalCtx *ctx, const SourceList *sl, Expr *where, bool *sel, size_t *n, size_t *order,
                       const int **key, int *nkey) {
    *n = 0;
    Scan sc;
    scan_init(&sc, sl, NULL, ctx);
    scan_narrow(&sc, where);
    if (key) *key = sc.ix ? sc.ix_key : NULL, *nkey = sc.ix ? sc.ix_nkey : 0;
    bool ok = true;
    while (scan_next(&sc, &ok)) {
        if (where) {
            Value w;
            if (!eval_expr(ctx, where, &w)) return false;
            if (value_truth(w) != 1) continue;
        }
        if (sel[sc.cur]) continue;
        if (order) order[*n] = sc.cur;
        (*n)++;
        sel[sc.cur] = true;
    }
    return ok;
}

static bool exec_delete(Db *db, Delete *d, Output *out, DbError *err) {
    SourceList sl;
    Source src;
    if (!single_source(db, d->table, d->table_off, &sl, &src, err)) return false;
    Table *t = src.t;
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, &sl, err);
    if (!bind_expr(d->where, &sl, err) || !agg_check_where(d->where, err)) return false;
    uint64_t all = !d->where && !db->ret ? cold_delete_all(t) : 0;
    if (all) {
        out_changes(out, (long long)all);
        return true;
    }
    if (!cold_write_rows(t, &sl, d->where, &ctx, !d->where)) return false;
    bool *del = arena_alloc(&db->stmt_arena, t->rows.len + 1);
    size_t n;
    if (!match_rows(&ctx, &sl, d->where, del, &n, NULL, NULL, NULL) || !check_unrun(&ctx, d->where)) return false;
    size_t o = 0;
    if (n) rows_writable(t);
    for (size_t r = 0; r < t->rows.len && n; r++) {
        Row *row = t->rows.items[r];
        if (del[r]) {
            ret_add(db, row);
            table_log(t, row->rowid);
            rows_gone(t, row);
            continue;
        }
        t->rows.items[o++] = row;
    }
    if (n) {
        t->rows.len = o;
        table_touch_ordered(t);
        table_reset_last_rowid(t); /* SQLite: next rowid = largest + 1 */
    }
    out_changes(out, (long long)n);
    return true;
}

static bool exec_update(Db *db, Update *u, uint32_t stmt_off, Output *out, DbError *err) {
    Arena *a = &db->stmt_arena;
    SourceList sl;
    Source src;
    if (!single_source(db, u->table, u->table_off, &sl, &src, err)) return false;
    Table *t = src.t;
    int *target = arena_alloc(a, sizeof(int) * (size_t)(u->n + 1));
    bool rowid_set = false;
    for (int i = 0; i < u->n; i++) {
        target[i] = table_find_column(t, u->cols[i]);
        /* SET rowid / oid / _rowid_: the INTEGER PRIMARY KEY, else the
         * rowid itself (slot ncols of the new values) */
        if (target[i] < 0 && is_rowid_name(u->cols[i]) && !t->fts) target[i] = t->ipk >= 0 ? t->ipk : t->ncols;
        if (target[i] >= 0 && (target[i] == t->ipk || target[i] == t->ncols)) rowid_set = true;
        if (target[i] < 0) {
            db_error(err, "no_such_column", u->col_offs[i], "no such column: %s", u->cols[i]);
            column_list_hint(err, t, u->cols[i]);
            return false;
        }
        if (target[i] < t->ncols && t->cols[target[i]].gen_sql) {
            return generated_write_error(t, target[i], u->col_offs[i], err);
        }
        if (!bind_expr(u->exprs[i], &sl, err)) return false;
    }
    if (!bind_expr(u->where, &sl, err) || !agg_check_where(u->where, err)) return false;
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, &sl, err);
    bool keyed = rowid_set; /* (a changed key must be compared with every row's) */
    for (int i = 0; i < u->n; i++) {
        for (size_t k = 0; k < t->keys.len; k++) {
            for (int c = 0; c < t->keys.items[k].n; c++) {
                int kc = t->keys.items[k].cols[c];
                keyed |= kc == target[i] || (kc >= 0 && t->cols[kc].gen_sql);
            }
        }
    }
    if (!cold_write_rows(t, &sl, u->where, &ctx, keyed || !u->where)) return false;
    bool *sel = arena_alloc(a, t->rows.len + 1);
    size_t n;
    size_t *order = arena_alloc_raw(a, sizeof(size_t) * (t->rows.len + 1));
    const int *key;
    int nkey;
    if (!match_rows(&ctx, &sl, u->where, sel, &n, order, &key, &nkey) || !check_unrun(&ctx, u->where)) return false;
    /* SQLite updates in its scan's order in one pass, but collects the
     * rowids first (and then goes in rowid order) when the scan's index
     * holds a changed column, WHERE has a subquery, the rowid changes or
     * OR REPLACE may delete rows */
    bool two_pass = rowid_set || u->conflict == OC_REPLACE || expr_has_subquery(u->where);
    for (int k = 0; k < nkey && !two_pass; k++) {
        for (int i = 0; i < u->n; i++) two_pass |= key[k] == target[i];
    }
    if (two_pass) {
        size_t x = 0;
        for (size_t r = 0; r < t->rows.len; r++) {
            if (sel[r]) order[x++] = r;
        }
    }
    /* embed() texts of the SET expressions computed together first */
    if (n >= 2) {
        EmbedBatch eb = {0};
        for (size_t r = 0; r < t->rows.len; r++) {
            if (!sel[r]) continue;
            ctx.row = t->rows.items[r]->vals;
            ctx.rowid = t->rows.items[r]->rowid;
            for (int i = 0; i < u->n; i++) embed_batch_add(&eb, &ctx, u->exprs[i]);
        }
        ctx.row = NULL;
        embed_batch_run(&eb);
        embed_batch_free(&eb);
    }
    /* New values for every matching row first (all read the old rows),
     * then new row blocks, then swap: a failure changes nothing. A SET
     * subquery that reads this table sees the rows updated before its
     * row, as in SQLite (they stand in the table while the values are
     * computed; the old rows come back before the checks). */
    bool progressive = false;
    for (int i = 0; i < u->n && !progressive && !t->fts; i++) progressive = expr_reads_table(u->exprs[i], t->name);
    Row **old_rows = progressive ? arena_alloc(a, sizeof(Row *) * (t->rows.len + 1)) : NULL;
    Value **vals = arena_alloc(a, sizeof(Value *) * (n + 1));
    size_t j = 0;
    bool vals_ok = true;
    for (size_t x = 0; x < n && vals_ok; x++) {
        size_t r = order[x];
        const Row *row = t->rows.items[r];
        ctx.row = row->vals;
        ctx.rowid = row->rowid;
        Value *nv = arena_alloc_raw(a, sizeof(Value) * (size_t)(t->ncols + 1));
        memcpy(nv, row->vals, sizeof(Value) * (size_t)t->ncols);
        nv[t->ncols] = v_int(row->rowid);
        for (int i = 0; i < u->n && vals_ok; i++) {
            Value v;
            if (!eval_expr(&ctx, u->exprs[i], &v)) {
                vals_ok = false;
                break;
            }
            if (target[i] == t->ncols) {
                nv[t->ncols] = apply_affinity(a, v, AFF_INTEGER);
                continue;
            }
            if (!convert_for_column(a, &t->cols[target[i]], v, &nv[target[i]], err, u->exprs[i]->off)) {
                vals_ok = false;
            }
        }
        if (!vals_ok) break;
        vals[j++] = nv;
        if (progressive) { /* the new row stands in until the checks */
            rows_writable(t);
            /* (values read from rows standing in now: copied, those rows go) */
            for (int i = 0; i < u->n; i++) nv[target[i]] = value_copy(a, nv[target[i]]);
            old_rows[r] = t->rows.items[r];
            int64_t rid = nv[t->ncols].type == VT_INT ? nv[t->ncols].u.i : row->rowid;
            if (t->ipk >= 0 && nv[t->ipk].type == VT_INT) rid = nv[t->ipk].u.i;
            t->rows.items[r] = row_new(t, nv, rid);
            table_touch(t);
        }
    }
    if (progressive) { /* the old rows back */
        for (size_t r = 0; r < t->rows.len; r++) {
            if (!old_rows[r]) continue;
            row_unref(t->rows.items[r]);
            t->rows.items[r] = old_rows[r];
        }
        table_touch(t);
        ctx.row = NULL;
    }
    if (!vals_ok) return false;
    for (int i = 0; i < u->n; i++) {
        if (!check_unrun(&ctx, u->exprs[i])) return false;
    }
    int64_t *rowids = arena_alloc(a, sizeof(int64_t) * (n + 1));
    for (j = 0; j < n; j++) rowids[j] = t->rows.items[order[j]]->rowid;
    /* rows are checked one by one, in the scan's order (see
     * Cons.src_rows); gone also collects the rows an OR REPLACE deletes,
     * skip the new rows not written */
    size_t *src_rows = order;
    size_t *jof = arena_alloc_raw(a, sizeof(size_t) * (t->rows.len + 1)); /* position → its j */
    for (j = 0; j < n; j++) jof[order[j]] = j;
    bool *gone = arena_alloc(a, t->rows.len + 1);
    bool *skip = arena_alloc(a, n + 1);
    OnConflict oc = (OnConflict)u->conflict;
    Cons cs;
    if (!cons_prepare(db, t, &sl, &cs, err)) return false;
    for (int i = 0; i < u->n; i++) cs.rowid_given |= target[i] == t->ncols;
    /* generated columns reading a changed column (in table order, so one
     * may read another recomputed before it) */
    bool *changed = arena_alloc(a, (size_t)t->ncols + 1);
    for (int i = 0; i < u->n; i++) changed[target[i]] = true;
    for (int c = 0; c < t->ncols; c++) {
        if (!cs.gens[c] || !cons_gen_reads(&cs, c, changed)) continue;
        changed[c] = true;
        if (n && !cons_model_ok(t, c, stmt_off, err)) return false;
        cons_embed_prefetch(&cs, c, vals, rowids, n);
        for (j = 0; j < n; j++) {
            Value v;
            int64_t rowid = t->ipk >= 0 && vals[j][t->ipk].type == VT_INT ? vals[j][t->ipk].u.i : rowids[j];
            if (!cons_generated(&cs, c, vals[j], rowid, &v)) return false;
            if (!convert_for_column(a, &t->cols[c], v, &vals[j][c], err, stmt_off)) return false;
        }
    }
    cs.src_rows = src_rows;
    size_t keep = n; /* OR FAIL: the rows updated before the failing one stay */
    if (!cons_check(&cs, vals, rowids, n, gone, skip, oc, false, rowid_set, stmt_off, err)) {
        if (oc != OC_FAIL || !is_constraint_error(err) || cs.done_rows == 0) return false;
        keep = cs.done_rows;
        memset(gone, 0, t->rows.len + 1);
        db->partial = true;
    }
    Row **fresh = arena_alloc(a, sizeof(Row *) * (n + 1));
    for (j = 0; j < keep; j++) fresh[j] = skip[j] ? NULL : row_new(t, vals[j], rowids[j]);
    bool deleted = false;
    size_t o = 0;
    if (n) rows_writable(t);
    for (size_t r = 0; r < t->rows.len; r++) {
        Row *row = t->rows.items[r];
        if (sel[r] && jof[r] >= keep) {
            t->rows.items[o++] = row; /* (OR FAIL: not reached) */
        } else if (sel[r]) {
            Row *nr = fresh[jof[r]];
            if (nr) {
                table_log(t, row->rowid);
                if (nr->rowid != row->rowid) table_log(t, nr->rowid);
                rows_gone(t, row);
                rows_put(t, nr);
                t->rows.items[o++] = nr;
            } else if (oc == OC_IGNORE) {
                t->rows.items[o++] = row; /* left as it was */
            } else {
                table_log(t, row->rowid);
                rows_gone(t, row); /* OR REPLACE: deleted by a later row */
                deleted = true;
            }
        } else if (gone[r]) {
            table_log(t, row->rowid);
            rows_gone(t, row); /* OR REPLACE deleted it */
            deleted = true;
        } else {
            t->rows.items[o++] = row;
        }
    }
    t->rows.len = o;
    if (rowid_set) table_touch(t);
    else table_touch_ordered(t);
    for (j = 0; j < keep; j++) ret_add(db, fresh[j]); /* (in update order) */
    if (rowid_set) table_mark_unsorted(t);
    n = cs.done_rows;
    if (rowid_set || deleted) table_reset_last_rowid(t);
    if (keep < n || db->partial) return false; /* (OR FAIL: the error stands) */
    out_changes(out, (long long)n);
    return true;
}

bool db_in_transaction(const Db *db) {
    return db->in_txn;
}

/* Does the statement change data, the schema or the branches? */
static bool stmt_writes(const Stmt *st) {
    if (st->explain) return false;
    switch (st->kind) {
    case ST_INSERT:
    case ST_UPDATE:
    case ST_DELETE:
    case ST_CREATE_TABLE:
    case ST_DROP_TABLE:
    case ST_ALTER_TABLE:
    case ST_CREATE_INDEX:
    case ST_CREATE_VECTOR_INDEX:
    case ST_DROP_INDEX:
    case ST_CREATE_VIEW:
    case ST_DROP_VIEW:
    case ST_CREATE_BRANCH:
    case ST_DROP_BRANCH: return true;
    case ST_PRAGMA: return pragma_is_check(st->pragma); /* (nobody commits while pages are counted) */
    default: return false;
    }
}

/* Does it need the committed state of the file at all? In a transaction
 * the first statement of any kind fixes the state the others see. */
static bool stmt_reads(const Db *db, const Stmt *st) {
    switch (st->kind) {
    case ST_PRAGMA: return pragma_is_check(st->pragma);
    case ST_BEGIN:
    case ST_COMMIT:
    case ST_ROLLBACK:
    case ST_RELEASE:
    case ST_ROLLBACK_TO: return false;
    case ST_SAVEPOINT: return db->in_txn;
    case ST_SELECT: return db->in_txn || st->nctes || !select_table_free(st->select);
    default: return true;
    }
}

static void file_damaged(DbError *err, uint32_t off) {
    memset(err, 0, sizeof *err);
    db_error(err, "internal_error", off, "cannot read the database file: database file is corrupt");
}

/* Brings the session to the state of the file the statement works on. */
static bool begin_for(Db *db, const Stmt *st, DbError *err) {
    if (db->open_error) {
        db_error(err, "internal_error", st->off, "%s", db->open_error);
        db_error_hint(err, "the file must be a minidb database, or a new path to create one; nothing was changed");
        return false;
    }
    if (!stmt_reads(db, st)) return true;
    if (!store_begin(db, stmt_writes(st), st->off, err)) return false;
    if (!db->branch_gone || st->kind == ST_USE_BRANCH) return true;
    db_error(err, "no_such_branch", st->off, "the current branch was dropped by another process");
    db_error_hint(err, "USE BRANCH main (or another branch) first");
    return false;
}

void db_prepare_check(Db *db, const char *text, size_t len, Output *out) {
    DbError err = {0};
    Params any = {.all_null = true};
    Stmt *st = parse_statement_params(&db->stmt_arena, text, len, &any, &err);
    bool ok = st != NULL;
    if (!st && !err.set) {
        db_error(&err, "syntax_error", 0, "the request holds no statement");
        db_error_hint(&err, "expected one SQL statement in \"sql\"");
    }
    if (st) ok = begin_for(db, st, &err);
    if (ok && st->kind == ST_SELECT) {
        for (int i = 0; i < st->nctes; i++) vec_push(&db->ctes, &st->ctes[i]);
        Output scratch;
        out_init(&scratch, NULL, true);
        db->dry++;
        ok = exec_select(db, st->select, &scratch, &err);
        db->dry--;
        out_free(&scratch);
    } else if (ok && (st->kind == ST_INSERT || st->kind == ST_UPDATE || st->kind == ST_DELETE)) {
        const char *name = st->kind == ST_INSERT ? st->insert->table
                           : st->kind == ST_UPDATE ? st->update->table
                                                   : st->del->table;
        uint32_t off = st->kind == ST_INSERT ? st->insert->table_off
                       : st->kind == ST_UPDATE ? st->update->table_off
                                               : st->del->table_off;
        if (!catalog_find(&db->catalog, name)) {
            db_error(&err, "no_such_table", off, "no such table: %s", name);
            table_list_hint(db, &err, name);
            ok = false;
        }
    }
    if (db->load_failed && !ok) file_damaged(&err, st ? st->off : 0);
    db->load_failed = false;
    store_end(db);
    if (ok) {
        out_ok(out);
    } else {
        if (!err.set) db_error(&err, "internal_error", 0, "statement failed");
        if (err.off == ERR_AT_STATEMENT) err.off = st ? st->off : 0;
        db_error_default_hint(&err);
        out_discard(out);
        int l, c;
        text_position(text, err.off <= len ? err.off : len, 1, 1, &l, &c);
        out_error(out, &err, l, c);
    }
    out_flush(out);
    for (size_t i = 0; i < db->temps.len; i++) table_free(db->temps.items[i]);
    db->temps.len = 0;
    db->ctes.len = 0;
    cold_end(db);
    cache_end();
    arena_reset(&db->stmt_arena);
}

/* INSERT, UPDATE, DELETE; with RETURNING, the changed rows are kept and
 * returned as rows instead of the count. */
static bool exec_dml(Db *db, Stmt *st, Output *out, DbError *err) {
    RetRows rr = {0};
    Output scratch;
    Output *o = out;
    if (st->nret) {
        db->ret = &rr;
        out_init(&scratch, NULL, true);
        o = &scratch;
    }
    bool ok = st->kind == ST_INSERT   ? exec_insert(db, st, o, err)
              : st->kind == ST_UPDATE ? exec_update(db, st->update, st->off, o, err)
                                      : exec_delete(db, st->del, o, err);
    if (st->nret) {
        db->ret = NULL;
        out_free(&scratch);
        const char *table = st->kind == ST_INSERT   ? st->insert->table
                            : st->kind == ST_UPDATE ? st->update->table
                                                    : st->del->table;
        if (ok) ok = returning_emit(db, st, table, &rr, out, err);
        ret_free(&rr);
    }
    return ok;
}

/* Runs st, or the statement in text. */
static void execute(Db *db, Stmt *st, const char *text, size_t len, int line, int col, const Params *params,
                    Output *out) {
    if (db->hub) hub_statement(db, true);
    DbError err = {0};
    datetime_statement_start();
    json_statement_start();
    bool commit_failed = false;
    if (!st) st = parse_statement_params(&db->stmt_arena, text, len, params, &err);
    uint32_t stmt_start = st ? st->off : 0;
    bool ok = false;
    bool writes = st && stmt_writes(st);
    if (writes) out_sync(out); /* (it may wait for the write lock) */
    if (st && !begin_for(db, st, &err)) st = NULL;
    if (st && keyed_select(db, st, out)) st = NULL, ok = out->brief = true;
    else out_sync(out);
    if (st && point_select(db, st, out, &err, &ok)) st = NULL; /* answered from one row */
    bool rows_change = writes && st && st->kind != ST_CREATE_BRANCH && st->kind != ST_DROP_BRANCH && st->kind != ST_PRAGMA;
    if (rows_change && db->hub && !db->in_txn) hub_implicit(db);
    if (st && st->explain) {
        for (int i = 0; i < st->nctes; i++) vec_push(&db->ctes, &st->ctes[i]);
        ok = exec_explain(db, st, out, &err);
        if (!ok && !err.set) db_error(&err, "internal_error", st->off, "statement failed");
        st = NULL; /* nothing to commit */
    }
    Table *cold = st && writes ? cold_write_begin(db, st) : NULL;
    if (st) {
        for (int i = 0; i < st->nctes; i++) vec_push(&db->ctes, &st->ctes[i]);
        switch (st->kind) {
        case ST_SELECT: ok = exec_select(db, st->select, out, &err); break;
        case ST_CREATE_TABLE: ok = exec_create_table(db, st->create, out, &err); break;
        case ST_DROP_TABLE: ok = exec_drop_table(db, st->drop, out, &err); break;
        case ST_INSERT:
        case ST_UPDATE:
        case ST_DELETE: ok = exec_dml(db, st, out, &err); break;
        case ST_BEGIN:
        case ST_COMMIT:
        case ST_ROLLBACK: ok = exec_txn(db, st->kind, st->off, out, &err); break;
        case ST_ALTER_TABLE: ok = exec_alter_table(db, st->alter, out, &err); break;
        case ST_CREATE_INDEX: ok = exec_create_index(db, st->index, out, &err); break;
        case ST_CREATE_VECTOR_INDEX: ok = exec_create_vector_index(db, st->vindex, out, &err); break;
        case ST_DROP_INDEX: ok = exec_drop_index(db, st->drop_index, out, &err); break;
        case ST_CREATE_BRANCH:
        case ST_USE_BRANCH:
        case ST_DROP_BRANCH: ok = exec_branch(db, st, out, &err); break;
        case ST_PRAGMA: ok = exec_pragma(db, st->pragma, out, &err); break;
        case ST_CREATE_VIEW: ok = exec_create_view(db, st, text, len, out, &err); break;
        case ST_DROP_VIEW: ok = exec_drop_view(db, st, out, &err); break;
        case ST_SAVEPOINT:
        case ST_RELEASE:
        case ST_ROLLBACK_TO: ok = exec_savepoint(db, st, out, &err); break;
        }
        if (!ok && !err.set) db_error(&err, "internal_error", st->off, "statement failed");
        if (!ok && db->in_txn && is_constraint_error(&err) &&
            ((st->kind == ST_INSERT && st->insert->conflict == OC_ROLLBACK) ||
             (st->kind == ST_UPDATE && st->update->conflict == OC_ROLLBACK))) {
            txn_end(db, false); /* OR ROLLBACK: the whole transaction goes */
        }
        bool partial = !ok && db->partial; /* OR FAIL: changes before the failing row stay */
        db->partial = false;
        if (table_sort_pending()) sort_tables(db);
        /* A statement outside a transaction, or COMMIT, is durable before
         * its line is printed. */
        if ((ok || partial) && rows_change) db->dirty = true;
        if (db->implicit_txn) {
            txn_end(db, ok || partial); /* (does nothing after OR ROLLBACK) */
            db->implicit_txn = false;
        }
        if (cold && ok) cold_write_settle(db, cold);
        if (partial && !db->in_txn) {
            DbError cerr = {0};
            if (!store_commit(db, &cerr)) commit_failed = true;
        }
        if (ok && !db->in_txn && !store_commit(db, &err)) {
            ok = false;
            commit_failed = true;
            err.off = st->off; /* (errors while running point to the statement's start) */
        }
    }
    if (cold) cold_write_end(db, cold, ok);
    if (db->load_failed && !ok) file_damaged(&err, stmt_start);
    db->load_failed = false; /* (a later statement may use other tables) */
    if (commit_failed) store_reset(db); /* the rows in memory are not what the file has */
    store_end(db);
    if (err.set && err.off == ERR_AT_STATEMENT) err.off = stmt_start;
    if (err.set) {
        db_error_default_hint(&err);
        out_discard(out);
        int l, c;
        size_t off = err.off <= len ? err.off : len;
        text_position(text, off, line, col, &l, &c);
        out_error(out, &err, l, c);
    }
    out_flush(out);
    if (colidx_made()) db->index_built = true;
    if (db->index_built && !db->in_txn) {
        out_sync(out);
        store_save_indexes(db);
    }
    for (size_t i = 0; i < db->temps.len; i++) table_free(db->temps.items[i]);
    db->temps.len = 0;
    db->ctes.len = 0;
    embed_prefetch_clear();
    cold_end(db);
    cache_end();
    arena_reset(&db->stmt_arena);
    if (db->hub) hub_statement(db, false);
}

void db_execute(Db *db, const char *text, size_t len, int line, int col, Output *out) {
    execute(db, NULL, text, len, line, col, NULL, out);
}

void db_execute_params(Db *db, const char *text, size_t len, int line, int col, const Params *params,
                       Output *out) {
    execute(db, NULL, text, len, line, col, params, out);
}

void db_execute_prep(Db *db, Prep *prep, const char *text, size_t len, const Params *params, Output *out) {
    execute(db, prep ? prep_bind(prep, params) : NULL, text, len, 1, 1, params, out);
}

bool db_execute_rows(Db *db, Prep *prep, const char *text, size_t len, const Params *sets, int n, Output *out) {
    Arena a;
    arena_init(&a, 1 << 18);
    Stmt *st = prep_bind_rows(prep, sets, n, &a);
    if (st) execute(db, st, text, len, 1, 1, NULL, out);
    arena_free(&a);
    return st && !out->failed;
}
