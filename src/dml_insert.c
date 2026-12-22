/* INSERT, also from a SELECT, OR …, and with ON CONFLICT clauses (upserts). */
#include "dml.h"
#include "cold_write.h"
#include "fts_index.h"
#include "rows.h"
#include "store.h"
#include "vcache.h"

#include <string.h>

/* Rows to insert, built completely before any is stored, so a failing
 * row stores nothing. */
typedef struct InsertBuf {
    Arena *a;
    Table *t;
    const Insert *ins;
    const int *target; /* value i goes to column target[i] */
    const bool *again; /* value i's column was named before: it is not used (NULL: none was) */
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
    if (b->again && b->again[i]) return true;
    if (c == b->t->ncols) {
        vals[c] = apply_affinity(b->a, v, AFF_INTEGER);
        return true;
    }
    return convert_for_column(b->a, b->t, c, v, &vals[c], err, off);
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
            if (!convert_for_column(b->a, t, c, v, &b->rows.items[r][c], err, b->off)) return false;
        }
    }
    for (int g = 0; g < cs->ngens; g++) {
        const int c = cs->gen_order[g];
        if (b->rows.len && !cons_model_ok(t, c, b->off, err)) return false;
        cons_embed_prefetch(cs, c, b->rows.items, NULL, b->rows.len);
        for (size_t r = 0; r < b->rows.len; r++) {
            Value v, *row = b->rows.items[r];
            int64_t rowid = t->ipk >= 0 && row[t->ipk].type == VT_INT ? row[t->ipk].u.i : 0;
            if (!cons_generated(cs, c, row, rowid, &v)) return false;
            if (!convert_for_column(b->a, t, c, v, &row[c], err, b->off)) return false;
        }
    }
    return true;
}

/* Rows that REPLACE deletes (marked in gone) leave the table. */
static void take_replaced(Table *t, const bool *gone) {
    const size_t n = t->rows.len;
    const bool *first = memchr(gone, true, n);
    if (!first) return;
    rows_writable(t);
    size_t o = (size_t)(first - gone);
    for (size_t r = o; r < n; r++) {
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

static bool insert_store(Db *db, InsertBuf *b, Output *out, DbError *err) {
    Table *t = b->t;
    SourceList sl;
    Source src;
    Cons cs;
    if (!single_source(db, t->name, 0, b->off, &sl, &src, err)) return false;
    if (!cons_prepare(db, t, &sl, &cs, err)) return false;
    if (!insert_fill(b, &cs, err)) return false;
    size_t n = b->rows.len;
    int rowid_col = t->ipk >= 0 ? t->ipk : cs.rowid_given ? t->ncols : -1;
    if (!cold_insert_rows(db, t, b->rows.items, n, rowid_col, err)) return false;
    int64_t *rowids = arena_alloc(b->a, sizeof(int64_t) * (n + 1));
    bool *skip = arena_alloc(b->a, n + 1);
    bool *gone = arena_alloc(b->a, t->rows.len + 1);
    if (!cons_check(&cs, b->rows.items, rowids, n, gone, skip, b->ins->conflict, true, false, b->off, err)) {
        db->failed = is_constraint_error(err) ? cs.failed : OC_NONE;
        if (db->failed == OC_FAIL) { /* the rows before the failing one stay */
            take_replaced(t, gone);
            for (size_t r = 0; r < cs.at; r++) {
                if (skip[r]) continue;
                table_insert_rowid(t, b->rows.items[r], rowids[r]);
                db->last_insert_rowid = rowids[r];
            }
            if (cs.done_rows && t->fts && !t->partial) fts_index_get(t, &db->stmt_arena);
            db->partial |= cs.done_rows > 0;
            out->changes = (long long)cs.done_rows;
        }
        return false;
    }
    take_replaced(t, gone);
    /* changes = rows inserted, also new rows a later one replaced */
    const long long changes = (long long)cs.done_rows;
    RowBulk *bulk = n >= 256 ? &db->bulk : NULL; /* (many rows lie together, and most stay) */
    for (size_t r = 0; r < n; r++) {
        if (skip[r]) continue;
        table_insert_bulk(bulk, t, b->rows.items[r], rowids[r]);
        ret_add(db, t->rows.items[t->rows.len - 1]);
        db->last_insert_rowid = rowids[r]; /* (last_insert_rowid()) */
    }
    /* keyword index: new rows are indexed now, not at the next query */
    if (t->fts && !t->partial) fts_index_get(t, &db->stmt_arena);
    out_changes(out, changes);
    return true;
}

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
    bool ok = true, stay = false; /* stay: FAIL keeps the rows before the failing one */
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
        ok = single_source(db, tname, 0, b->off, &sl, &src, err) && cons_prepare(db, t, &sl, &cs, err) &&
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
        /* excluded's rowid if the row brings none: the one it would get */
        const int64_t own = rowid_known ? rowid : (t->rows.len || t->autoinc) && t->last_rowid < INT64_MAX ? t->last_rowid + 1 : 1;
        /* NOT NULL and CHECK count before any conflict, as in SQLite */
        int checked = 1;
        if (ok) {
            if (t->ipk >= 0 && !rowid_known) full[t->ipk] = v_int(own);
            checked = cons_row_checks(&cs, full, own, ins->conflict, b->off, err);
            if (t->ipk >= 0 && !rowid_known) full[t->ipk] = v_null();
            ok = checked != 0;
            if (!ok && is_constraint_error(err)) db->failed = cs.failed, stay = cs.failed == OC_FAIL;
        }
        Row *hit = NULL;
        const Upsert *u = NULL;
        for (int k = 0; ok && k < ins->nups && !hit; k++) {
            u = &ins->ups[k];
            ok = upsert_find(db, t, u, full, rowid_known, rowid, &hit, err);
        }
        vec_free(&one.rows);
        if (!ok) break;
        if (checked < 0) continue; /* (IGNORE) */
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
            stay = !ok && db->failed == OC_FAIL;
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
                if (c != t->ncols && c != t->ipk && !(b->again && b->again[i])) excl[c] = b->given.items[r][i];
            }
        }
        if (t->ipk >= 0 && !rowid_known) excl[t->ipk] = v_int(own);
        ok = upsert_values(db, t, u, hit, excl, own, nv, &apply, err);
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
    txn_stmt_end(db, ok || stay);
    db->partial |= stay && changes > 0;
    if (ok) out_changes(out, changes);
    else out->changes = changes;
    return ok;
}

bool exec_insert(Db *db, Stmt *st, Output *out, DbError *err) {
    Insert *ins = st->insert;
    Arena *a = &db->stmt_arena;
    Table *t = db_table_in(db, ins->table, ins->schema);
    if (!t) {
        db_error(err, "no_such_table", ins->table_off, "no such table: %s%s", schema_prefix(ins->schema), ins->table);
        table_list_hint(db, err, ins->table);
        return false;
    }
    if (t->view_sql) return view_write_error(t, ins->table_off, err);
    if (ins->batch && t->conflicts) return db_error(err, "internal_error", st->off, "one row at a time");
    if (is_fts_command(t, ins)) return fts_command(db, t, ins, out, err);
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
    bool *again = NULL; /* INSERT INTO t (a, a): the first counts, as in SQLite */
    for (int i = 1; i < ntarget && ins->cols; i++) {
        if (target[i] == t->ncols || target[i] == t->ipk) continue;
        for (int j = 0; j < i; j++) {
            if (target[j] != target[i]) continue;
            if (!again) again = arena_alloc(a, (size_t)ntarget);
            again[i] = true;
        }
    }
    InsertBuf b = {.a = a, .t = t, .ins = ins, .target = target, .again = again, .ntarget = ntarget, .off = st->off};
    bool ok;
    if (ins->select) {
        b.off = ins->select_off;
        RowSink sink = {.begin = insert_sink_begin, .row = insert_sink_row, .ud = &b, .err = err};
        ok = run_select(db, ins->select, &sink, err, NULL);
    } else {
        ok = insert_values(db, &b, err);
    }
    if (ok) {
        b.off = st->off;
        ok = ins->nups ? insert_upsert(db, &b, out, err) : insert_store(db, &b, out, err);
    }
    if (ok && !ins->nups && b.rows.len) {
        bool vectors = false;
        for (int c = 0; c < t->ncols; c++) vectors |= t->cols[c].vec_dims > 0;
        if (vectors && !db->loaded) db->loaded = xstrndup(t->name, strlen(t->name)), db->loaded_rows = b.rows.len;
    }
    vec_free(&b.rows);
    vec_free(&b.given);
    return ok;
}
