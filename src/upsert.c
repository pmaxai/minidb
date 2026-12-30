/* RETURNING and the ON CONFLICT parts of INSERT (SPEC stage 13; see
 * exec_int.h): finding the row a new row conflicts with, the DO UPDATE
 * values (with excluded.*), and the RETURNING rows. The INSERT loop that
 * uses them is dml_insert.c's insert_upsert. */
#include "keyidx.h"
#include "xindex.h"
#include "exec_int.h"
#include "astwalk.h"
#include "cold_write.h"
#include "dml.h"
#include "fkey.h"
#include "insert_int.h"
#include "store.h"
#include "xvals.h"

#include <string.h>

void ret_add(Db *db, Row *r) {
    if (!db->ret || !r) return;
    row_ref(r);
    vec_push(&db->ret->rows, r);
}

void ret_free(RetRows *rr) {
    for (size_t i = 0; i < rr->rows.len; i++) row_unref(rr->rows.items[i]);
    vec_free(&rr->rows);
}

static Expr *column_expr(Arena *a, const char *name, uint32_t off) {
    Expr *e = arena_alloc(a, sizeof(Expr));
    e->kind = EX_COLUMN;
    e->name = name;
    e->off = off;
    return e;
}

/* Whether e can fail on a row (then the changes must be undone): anything
 * but columns, constants and operators on them. */
static bool may_fail(const Expr *e) {
    if (!e) return false;
    if (e->sub || e->kind == EX_FUNC || e->kind == EX_LIKE || e->kind == EX_MATCH) return true;
    if (may_fail(e->a) || may_fail(e->b) || may_fail(e->c)) return true;
    for (int i = 0; i < e->nargs; i++) {
        if (may_fail(e->args[i])) return true;
    }
    return false;
}

bool returning_may_fail(const Stmt *st) {
    for (int i = 0; i < st->nret; i++) {
        if (may_fail(st->ret[i].e)) return true;
    }
    return false;
}

/* Binding made the names the table's, which may go away with this version
 * of it. */
static void own_names(Arena *a, Expr *e) {
    if (!e) return;
    if (e->kind == EX_COLUMN) e->name = arena_strndup(a, e->name, strlen(e->name));
    own_names(a, e->a);
    own_names(a, e->b);
    own_names(a, e->c);
    for (int i = 0; i < e->nargs; i++) own_names(a, e->args[i]);
}

bool returning_check(Db *db, const Stmt *st, const char *table, DbError *err) {
    Table *t = table_def_in(db, table, 0);
    if (!t || t->view_sql) return true; /* (the statement itself says so) */
    Source src = {.t = t, .name = t->name};
    SourceList sl = {&src, 1, t->ncols + 1};
    for (int i = 0; i < st->nret; i++) {
        Expr *e = st->ret[i].e;
        if (e->kind == EX_STAR) continue;
        if (!bind_expr(e, &sl, err)) return false;
        own_names(&db->stmt_arena, e);
        if (agg_find(e)) {
            db_error(err, "misuse_of_aggregate", e->off, "aggregate functions are not allowed in RETURNING");
            db_error_hint(err, "RETURNING lists values of each changed row; aggregate them with a SELECT instead");
            return false;
        }
    }
    return true;
}

bool returning_emit(Db *db, const Stmt *st, const char *table, RetRows *rr, Output *out, DbError *err) {
    Arena *a = &db->stmt_arena;
    Table *t = table_def_in(db, table, 0);
    if (!t) return db_error(err, "internal_error", ERR_AT_STATEMENT, "RETURNING: the table is gone");
    Source src = {0};
    src.t = t;
    src.name = t->name;
    SourceList sl = {&src, 1, t->ncols + 1};
    VEC(Expr *) exprs = {0};
    VEC(const char *) names = {0};
    bool ok = true;
    for (int i = 0; i < st->nret && ok; i++) {
        ResultCol *rc = &st->ret[i];
        if (rc->e->kind == EX_STAR) {
            for (int c = 0; c < t->ncols; c++) {
                Expr *e = column_expr(a, t->cols[c].name, rc->e->off);
                ok = bind_expr(e, &sl, err);
                vec_push(&exprs, e);
                vec_push(&names, t->cols[c].name);
            }
            continue;
        }
        ok = bind_expr(rc->e, &sl, err);
        vec_push(&exprs, rc->e);
        vec_push(&names, rc->alias ? rc->alias : rc->e->kind == EX_COLUMN ? rc->e->name : rc->text);
    }
    if (ok) {
        EvalCtx ctx;
        eval_ctx_for(&ctx, db, &sl, err);
        Value *vals = arena_alloc(a, sizeof(Value) * (exprs.len + 1));
        out_begin_rows(out, (int)exprs.len, names.items);
        const bool memo = db->memo;
        db->memo = true; /* (nothing changes any more) */
        for (size_t r = 0; r < rr->rows.len && ok; r++) {
            const Row *row = rr->rows.items[r];
            ctx.row = row->vals;
            ctx.rowid = row->rowid;
            for (size_t i = 0; i < exprs.len && ok; i++) ok = eval_expr(&ctx, exprs.items[i], &vals[i]);
            if (ok) out_row(out, vals);
        }
        db->memo = memo;
        if (ok) out_end_rows(out);
    }
    vec_free(&exprs);
    vec_free(&names);
    return ok;
}

/* The column indexes of an ON CONFLICT target, checked against the
 * table's PRIMARY KEY / UNIQUE keys as SQLite does. */
static bool target_cols(const Table *t, const Upsert *u, int *cols, const TableKey **match, DbError *err) {
    *match = NULL;
    for (int i = 0; i < u->ntarget; i++) {
        cols[i] = table_find_column(t, u->target[i]);
        if (cols[i] < 0 && names_rowid(t, u->target[i])) {
            cols[i] = t->ipk; /* (or -1: a rowid without a column) */
        } else if (cols[i] < 0) {
            db_error(err, "no_such_column", u->target_offs[i], "no such column: %s", u->target[i]);
            column_list_hint(err, t, u->target[i]);
            return false;
        }
    }
    if (u->ntarget == 1 && cols[0] == t->ipk) return true;
    for (size_t k = 0; k < t->keys.len; k++) {
        const TableKey *key = &t->keys.items[k];
        if (key->n != u->ntarget) continue;
        bool same = true;
        for (int i = 0; i < key->n && same; i++) {
            bool in = false;
            for (int j = 0; j < u->ntarget; j++) in = in || key->cols[i] == cols[j];
            same = in;
        }
        if (same) {
            *match = key;
            return true;
        }
    }
    db_error(err, "syntax_error", u->off, "ON CONFLICT clause does not match any PRIMARY KEY or UNIQUE constraint");
    db_error_hint(err, "name the columns of a PRIMARY KEY or UNIQUE constraint of %s", t->name);
    return false;
}

/* The existing row whose key columns hold the same values as row under
 * the key's collations (NULLs never match); NULL if none. */
Row *row_with_key(Table *t, const TableKey *k, const Value *row, bool many) {
    for (int i = 0; i < k->n; i++) {
        if (row[k->cols[i]].type == VT_NULL) return NULL;
    }
    bool used;
    Row *hit = key_find(t, k, row, many, &used);
    if (used) return hit;
    for (size_t r = 0; r < t->rows.len; r++) {
        Row *e = t->rows.items[r];
        bool eq = true;
        for (int i = 0; i < k->n && eq; i++) eq = value_compare_coll(e->vals[k->cols[i]], row[k->cols[i]], key_coll(t, k, i)) == 0;
        if (eq) return e;
    }
    return NULL;
}

Row *row_with_rowid(const Table *t, int64_t rowid) {
    const long at = t->unsorted ? -1 : rowid_position(t, rowid);
    if (!t->unsorted) return at >= 0 ? t->rows.items[at] : NULL;
    for (size_t r = 0; r < t->rows.len; r++) {
        if (t->rows.items[r]->rowid == rowid) return t->rows.items[r];
    }
    return NULL;
}

bool upsert_stays_cold(Db *db, Table *t, const Insert *ins) {
    if (!table_cold(t) || t->fts || ins->conflict == OC_FAIL || ins->conflict == OC_ROLLBACK || ins->conflict == OC_REPLACE) return false;
    int *cols = arena_alloc(&db->stmt_arena, sizeof *cols * (size_t)(t->ncols + 1));
    for (int k = 0; k < ins->nups; k++) {
        const Upsert *u = &ins->ups[k];
        if (!u->do_update) continue;
        if (expr_has_subquery(u->where) || u->n > t->ncols) return false; /* (it may read the table as it changes) */
        for (int i = 0; i < u->n; i++) {
            cols[i] = table_find_column(t, u->cols[i]);
            if (cols[i] < 0 || cols[i] == t->ipk || expr_has_subquery(u->exprs[i])) return false;
        }
        if (sets_unique(db, t, cols, u->n)) return false;
        const Update up = {.table = ins->table, .cols = u->cols, .n = u->n};
        FkPlan plan;
        DbError err = {0};
        if (!fk_plan(db, t, ST_UPDATE, &up, NULL, OC_ABORT, ins->table_off, &plan, &err) || plan >= FK_AFTER) return false;
    }
    return cold_write_few(db, t, 1);
}

/* Is a column generated, or its DEFAULT perhaps not the same each time? */
static bool changing(const Cons *cs, int col) {
    const Expr *e = cs->defaults[col];
    while (e && e->kind == EX_UNARY) e = e->a;
    return cs->gens[col] || (e && e->kind != EX_LITERAL);
}

/* The stand-in t gets the rows that b's new ones may meet. */
static bool upsert_rows(Db *db, Table *t, const InsertBuf *b, DbError *err) {
    Arena *a = b->a;
    InsertBuf all = *b;
    all.t = t;
    memset(&all.rows, 0, sizeof all.rows);
    const size_t w = sizeof(Value) * (size_t)(t->ncols + 1);
    for (size_t r = 0; r < b->rows.len; r++) vec_push(&all.rows, memcpy(arena_alloc_raw(a, w), b->rows.items[r], w));
    SourceList sl;
    Source src;
    Cons cs;
    bool ok = single_source(db, t->name, 0, b->off, &sl, &src, err) && cons_prepare(db, t, &sl, &cs, err), whole = false;
    /* a key with a value that is another one the next time, or a generated one: all rows */
    int nxp;
    const XPath *xp = xpaths_of(db, t, &nxp);
    for (size_t k = 0; ok && k < t->keys.len; k++) {
        for (int i = 0; i < t->keys.items[k].n; i++) whole |= changing(&cs, t->keys.items[k].cols[i]);
    }
    for (int x = 0; ok && x < nxp; x++) {
        for (int i = 0; i < xp[x].nreads; i++) whole |= changing(&cs, xp[x].reads[i]);
    }
    cs.ngens = 0;
    if (ok && !insert_fill(&all, &cs, err)) { /* (found again when that row has its turn) */
        *err = (DbError){0};
        whole = true;
    }
    ok = ok && cold_insert_rows(db, t, all.rows.items, all.rows.len, t->ipk >= 0 ? t->ipk : cs.rowid_given ? t->ncols : -1, whole, err);
    vec_free(&all.rows);
    return ok;
}

Table *upsert_stand_in(Db *db, const InsertBuf *b, const char *name, bool *ok, DbError *err) {
    Table *t = cold_write_action(db, name);
    if (t) *ok = upsert_rows(db, t, b, err);
    return t;
}

bool upsert_find(Db *db, Table *t, const Upsert *u, const Value *row, bool rowid_known, int64_t rowid, Row **hit,
                 DbError *err) {
    *hit = NULL;
    int cols[64];
    if (u->ntarget) {
        const TableKey *key;
        if (!target_cols(t, u, cols, &key, err)) return false;
        if (!key) { /* the rowid */
            if (rowid_known) *hit = row_with_rowid(t, rowid);
            return true;
        }
        *hit = row_with_key(t, key, row, false);
        return true;
    }
    /* no target: the rowid, then every uniqueness constraint, the newest
     * first (as SQLite's index list) */
    if (rowid_known && (*hit = row_with_rowid(t, rowid))) return true;
    XKey *xk = NULL; /* unique indexes on expressions / partial ones */
    int nx = 0;
    EvalCtx ctx;
    Source src = {.t = t, .name = t->name};
    SourceList sl = {&src, 1, t->ncols + 1};
    if (t->xindexes.len) {
        if (!xkeys_prepare(db, t, &sl, &xk, &nx, err)) return false;
        eval_ctx_for(&ctx, db, &sl, err);
    }
    bool ok = true;
    int x = nx - 1;
    for (size_t k = t->keys.len; ok && !*hit && (k > 0 || x >= 0);) {
        if (k == 0 || (x >= 0 && xk[x].x->seq > t->keys.items[k - 1].seq)) {
            long r, j;
            bool found;
            ok = xkey_clash(&ctx, &xk[x--], t, row, rowid_known ? rowid : 0, NULL, NULL, &r, &j, &found, err);
            if (ok && found && r >= 0) *hit = t->rows.items[r];
        } else {
            *hit = row_with_key(t, &t->keys.items[--k], row, false);
        }
    }
    if (t->xindexes.len) xkeys_free(xk, nx);
    return ok;
}

/* The names a DO UPDATE may use: the row's and excluded's. */
static bool bind_do_update(Db *db, Table *t, const Upsert *u, Source src[2], SourceList *sl, DbError *err) {
    memset(src, 0, 2 * sizeof src[0]);
    src[0].t = t;
    src[0].name = u->alias ? u->alias : t->name;
    src[1].t = t;
    src[1].name = "excluded";
    src[1].by_name = true;
    src[1].base = t->ncols + 1;
    src[1].hidden = arena_alloc(&db->stmt_arena, (size_t)t->ncols + 1); /* excluded.col only by its qualified name */
    memset(src[1].hidden, 1, (size_t)t->ncols);
    *sl = (SourceList){src, 2, 2 * (t->ncols + 1)};
    for (int i = 0; i < u->n; i++) {
        if (!bind_expr(u->exprs[i], sl, err)) return false;
    }
    return bind_expr(u->where, sl, err);
}

bool upsert_names(Db *db, Table *t, const Upsert *u, DbError *err) {
    Source src[2];
    SourceList sl;
    return !u->do_update || bind_do_update(db, t, u, src, &sl, err);
}

bool upsert_key(const Table *t, const Upsert *u, const TableKey **key, DbError *err) {
    int cols[64];
    return u->ntarget <= 64 && target_cols(t, u, cols, key, err);
}

bool upsert_check(Db *db, Table *t, const Upsert *u, DbError *err) {
    int cols[64];
    const TableKey *key;
    Source src[2];
    SourceList sl;
    if (u->ntarget > 64) return db_error(err, "too_complex", u->off, "too many ON CONFLICT columns (at most 64)");
    if (u->ntarget && !target_cols(t, u, cols, &key, err)) return false;
    if (!u->do_update) return true;
    for (int i = 0; i < u->n; i++) {
        if (table_find_column(t, u->cols[i]) >= 0 || names_rowid(t, u->cols[i])) continue;
        db_error(err, "no_such_column", u->col_offs[i], "no such column: %s", u->cols[i]);
        column_list_hint(err, t, u->cols[i]);
        return false;
    }
    return bind_do_update(db, t, u, src, &sl, err);
}

struct UpsertRun {
    Db *db;
    Table *t;
    const Upsert *u;
    Source src[2];
    SourceList sl;
    EvalCtx ctx;
    Value *wide;  /* the row met, then the proposed one, each with its rowid */
    bool each;    /* bound again for each row: a subquery in it looks at them */
    bool memo;    /* … or at tables that stay as they are: it is bound once, as in a SELECT */
};

bool upsert_reads_changing(const Db *db, const Table *t, const Expr *e) {
    if (!expr_has_subquery(e)) return false;
    if (t->triggers.len || db->temp_triggers || (fk_on(db) && fk_matters((Db *)db, t)) || expr_reads_table(e, t->name)) return true;
    size_t it = 0;
    for (const HmEntry *x; hm_next(&db->catalog.tables, &it, &x);) {
        const Table *v = x->value;
        if (v->view_sql && expr_reads_table(e, v->name)) return true;
    }
    return false;
}

static bool run_bind(UpsertRun *x, DbError *err) {
    if (!bind_do_update(x->db, x->t, x->u, x->src, &x->sl, err)) return false;
    eval_ctx_for(&x->ctx, x->db, &x->sl, err);
    x->ctx.row = x->wide;
    return true;
}

UpsertRun *upsert_run(Db *db, Table *t, const Upsert *u, DbError *err) {
    UpsertRun *x = arena_alloc(&db->stmt_arena, sizeof *x);
    *x = (UpsertRun){.db = db, .t = t, .u = u, .each = upsert_reads_changing(db, t, u->where), .memo = db->memo};
    for (int i = 0; i < u->n; i++) x->each = x->each || upsert_reads_changing(db, t, u->exprs[i]);
    x->memo = x->memo || !x->each;
    x->wide = arena_alloc(&db->stmt_arena, sizeof(Value) * (size_t)(2 * (t->ncols + 1) + 1));
    return x->each || run_bind(x, err) ? x : NULL;
}

bool upsert_values(UpsertRun *x, const Value *old, int64_t old_rowid, const Value *proposed, int64_t prowid, Value *out, bool *apply, DbError *err) {
    const Table *t = x->t;
    const Upsert *u = x->u;
    if (x->each && !run_bind(x, err)) return false;
    memcpy(x->wide, old, sizeof(Value) * (size_t)t->ncols);
    x->wide[t->ncols] = v_int(old_rowid);
    memcpy(x->wide + t->ncols + 1, proposed, sizeof(Value) * (size_t)t->ncols);
    x->wide[2 * t->ncols + 1] = v_int(prowid);
    x->ctx.err = err;
    x->ctx.rowid = old_rowid;
    const bool memo = x->db->memo;
    x->db->memo = x->memo;
    *apply = true;
    bool ok = !u->where || eval_test(&x->ctx, u->where, false, apply);
    for (int i = 0; i < u->n && ok && *apply; i++) {
        ok = eval_expr(&x->ctx, u->exprs[i], &out[i]);
        if (ok) out[i] = value_copy(&x->db->stmt_arena, out[i]);
    }
    x->db->memo = memo;
    return ok;
}
