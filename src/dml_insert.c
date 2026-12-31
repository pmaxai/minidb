/* INSERT, also from a SELECT, OR …, and with ON CONFLICT clauses (upserts). */
#include "insert_int.h"
#include "astwalk.h"
#include "byrow.h"
#include "cold_write.h"
#include "colindex.h"
#include "fts_index.h"
#include "keyidx.h"
#include "rows.h"
#include "store.h"
#include "temp.h"
#include "fkey.h"
#include "labels.h"
#include "trigger.h"
#include "vcache.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Does clause u look for the rowid (alone)? */
static bool rowid_clause(const Table *t, const Upsert *u) {
    if (u->ntarget != 1) return !u->ntarget;
    const int c = table_find_column(t, u->target[0]);
    return c >= 0 ? c == t->ipk : names_rowid(t, u->target[0]);
}

/* SQLite (of the tests, up to 3.54) looks for the rowid before it gives a new
 * row's values their columns' types, unless a CHECK or a generated column
 * needs them first: after a conflict on the rowid excluded.* has the values
 * as given. (Not here if a subquery reads them: lookups take a column's values to have its type.) */
static bool shows_given(const Table *t, const Insert *ins) {
    bool any = false;
    for (int k = 0; k < ins->nups; k++) any |= ins->ups[k].do_update && rowid_clause(t, &ins->ups[k]);
    for (int c = 0; c < t->ncols; c++) any = any && !t->cols[c].gen_sql;
    for (int k = 0; k < ins->nups && any; k++) {
        const Upsert *u = &ins->ups[k];
        for (int i = 0; i < u->n && any; i++) any = !expr_has_subquery(u->exprs[i]);
        any = any && !(u->where && expr_has_subquery(u->where));
    }
    return any && !t->nchecks;
}

static void keep_given(InsertBuf *b, const Value *src) {
    if (!b->as_given) return;
    Value *g = arena_alloc(b->a, sizeof(Value) * (size_t)(b->ntarget + 1));
    for (int i = 0; i < b->ntarget; i++) g[i] = value_copy(b->a, src[i]);
    vec_push(&b->given, g);
}

Value *insert_excluded(const InsertBuf *b, const Upsert *u, size_t r, Value *full, int64_t own, bool rowid_known,
                       int64_t hit) {
    const Table *t = b->t;
    Value *excl = full;
    if (b->as_given && rowid_known && hit == own && rowid_clause(t, u)) {
        excl = arena_alloc_raw(b->a, sizeof(Value) * (size_t)(t->ncols + 1));
        memcpy(excl, full, sizeof(Value) * (size_t)(t->ncols + 1));
        for (int i = 0; i < b->ntarget; i++) {
            const int c = b->target[i];
            if (c == t->ncols || c == t->ipk || (b->again && b->again[i])) continue;
            const Value v = b->given.items[r][i];
            excl[c] = v.type == VT_INT && t->cols[c].aff == AFF_REAL ? v_real((double)v.u.i) : v; /* (reading a REAL column makes it one) */
        }
    }
    if (t->ipk >= 0 && !rowid_known) excl[t->ipk] = v_int(own);
    return excl;
}

static bool count_error(InsertBuf *b, int nvals, DbError *err) {
    const Table *t = b->t;
    char list[400];
    size_t n = 0;
    for (int i = 0; i < b->ntarget && n < sizeof list; i++) {
        const int c = b->target[i];
        n += (size_t)snprintf(list + n, sizeof list - n, "%s%s", i ? ", " : "", c == t->ncols ? "rowid" : t->cols[c].name);
    }
    if (b->ins->cols) {
        db_error(err, "syntax_error", b->off, "%d values for %d columns", nvals, b->ntarget);
        db_error_hint(err, "expected %d value%s per row, found %d; the columns named: %s", b->ntarget, b->ntarget == 1 ? "" : "s", nvals, list);
        return false;
    }
    db_error(err, "syntax_error", b->off, "table %s has %d columns but %d values were supplied", t->name, b->ntarget, nvals);
    db_error_hint(err, "expected %d value%s per row, found %d; columns of %s: %s (to leave some out, name the others: INSERT INTO %s (…))", b->ntarget,
                  b->ntarget == 1 ? "" : "s", nvals, t->name, list, t->name);
    return false;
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
        Value *given = b->as_given ? arena_alloc(b->a, sizeof(Value) * (size_t)(b->ntarget + 1)) : NULL;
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
bool insert_fill(InsertBuf *b, Cons *csp, DbError *err) {
    Cons *cs = csp;
    Table *t = b->t;
    for (int i = 0; i < b->ntarget; i++) cs->rowid_given |= b->target[i] == t->ncols;
    bool *given = arena_alloc(b->a, (size_t)t->ncols + 1);
    for (int i = 0; i < b->ntarget; i++) given[b->target[i]] = true;
    for (int c = 0; c < t->ncols; c++) {
        if (given[c] || !cs->defaults[c] || c == t->ipk) continue; /* (an INTEGER PRIMARY KEY gets the next number) */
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
            if (cs->late && cs->late[c] && row[t->ipk].type != VT_INT) { /* (cons_late, when it has its number) */
                row[c] = v_null();
                continue;
            }
            int64_t rowid = t->ipk >= 0 && row[t->ipk].type == VT_INT ? row[t->ipk].u.i : 0;
            if (!cons_generated(cs, c, row, rowid, &v)) return false;
            if (!convert_for_column(b->a, t, c, v, &row[c], err, b->off)) return false;
        }
    }
    return true;
}

static int by_pos(const void *a, const void *b) {
    const size_t x = *(const size_t *)a, y = *(const size_t *)b;
    return (x > y) - (x < y);
}

/* The rows that REPLACE deletes (cs->gone) leave the table. A new row with
 * the rowid of one of them (as nearly always) takes its place at once:
 * placed[j] = its Row (NULL: new row j is still to be added). The deleted
 * ones, given back, live until those are added (let_go): their values may
 * be texts of these rows (REPLACE INTO t SELECT … FROM t). */
static Row **take_replaced(Table *t, Cons *cs, Value **vals, const int64_t *rowids, const bool *skip, size_t n,
                          Row **placed) {
    Arena *a = cs->ctx.arena;
    const size_t m = cs->ngone;
    if (!m) return NULL;
    size_t *pos = cs->gone;
    qsort(pos, m, sizeof *pos, by_pos);
    Row **old = arena_alloc(a, sizeof(Row *) * m), **fresh = arena_alloc(a, sizeof(Row *) * m);
    for (size_t i = 0; i < m; i++) {
        old[i] = t->rows.items[pos[i]];
        row_ref(old[i]);
    }
    size_t left = m;
    for (size_t j = 0; j < n && !t->unsorted; j++) {
        if (skip[j]) continue;
        size_t lo = 0, hi = m; /* (rows in rowid order: so are those of pos) */
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2;
            if (old[mid]->rowid < rowids[j]) lo = mid + 1;
            else hi = mid;
        }
        if (lo == m || old[lo]->rowid != rowids[j]) continue;
        fresh[lo] = placed[j] = row_new(t, vals[j], rowids[j]);
        left--;
    }
    const uint64_t v0 = t->version;
    const bool note = m <= NOTES_MOST && !t->unsorted;
    rows_own(t);
    if (left == 0) keys_out(t, v0, pos, old, fresh, m);
    else keys_deleted(t, v0, pos, old, m);
    for (size_t i = 0; i < m; i++) {
        table_log(t, old[i]->rowid);
        if (note) notes_row(t, old[i]->rowid);
        rows_gone(t, old[i]);
        if (!fresh[i]) continue;
        rows_put(t, fresh[i]);
        rows_set(t, pos[i], fresh[i]);
    }
    if (left == 0) {
        if (note) table_touch_noted(t);
        else table_touch_ordered(t);
        keys_in(t, v0, pos, fresh, m);
        colidx_changed(t, v0, NULL, pos, fresh, m);
        return old;
    }
    const size_t old_len = t->rows.len;
    size_t *none = arena_alloc_raw(a, sizeof(size_t) * m), k = 0; /* places without a row now */
    for (size_t i = 0; i < m; i++) {
        if (!fresh[i]) none[k++] = pos[i];
    }
    rows_remove(t, none, k);
    for (size_t i = m; t->unsorted && i-- > 0;) t->sorted_len -= !fresh[i] && pos[i] < t->sorted_len;
    if (note) table_touch_noted(t);
    else table_touch_ordered(t);
    if (left == m) keys_carry(t, v0);
    table_reset_last_rowid(t);
    colidx_changed(t, v0, NULL, pos, fresh, m);
    colidx_deleted(t, t->version, old_len, none, k);
    return old;
}

static void let_go(Row **old, size_t n) {
    for (size_t i = 0; old && i < n; i++) row_unref(old[i]);
}

static void note_stored(Db *db, const Table *t, int64_t rowid) {
    db->stored_rowid = rowid;
    if (!t->norowid) db->last_insert_rowid = rowid; /* (last_insert_rowid()) */
}

/* Where the new rows of a WITHOUT ROWID table go (labels.h). */
static bool find_labels(Db *db, InsertBuf *b, Cons *cs, DbError *err) {
    Table *t = b->t;
    const size_t n = b->rows.len;
    const TableKey *k = labels_key(t);
    int64_t *labels = arena_alloc(b->a, sizeof *labels * (n + 1));
    const int oc = b->ins->conflict == OC_NONE ? k->conflict : (int)b->ins->conflict;
    if (!cons_key_defaults(cs, b->rows.items, n, k, b->ins->conflict, b->off, err)) return false;
    LabelKeys *keys = arena_alloc(b->a, sizeof *keys);
    if (!labels_find(t, b->rows.items, NULL, n, oc == OC_REPLACE, labels, keys, b->a)) { /* (no number left between two) */
        if (!cold_write_complete(db, t)) return db_error(err, "internal_error", ERR_AT_STATEMENT, "statement failed");
        labels_find(t, b->rows.items, NULL, n, oc == OC_REPLACE, labels, keys, b->a);
    }
    if (n) cs->labels = keys;
    for (size_t r = 0; r < n; r++) b->rows.items[r][t->ncols] = v_int(labels[r]);
    cs->rowid_given = true;
    return true;
}

bool insert_store(Db *db, InsertBuf *b, Output *out, DbError *err) {
    Table *t = b->t;
    SourceList sl;
    Source src;
    Cons cs;
    if (!single_source(db, t->name, 0, b->off, &sl, &src, err)) return false;
    if (!cons_prepare(db, t, &sl, &cs, err)) return false;
    if (!b->filled && !insert_fill(b, &cs, err)) return false;
    for (int i = 0; i < b->ntarget; i++) cs.rowid_given |= b->target[i] == t->ncols;
    size_t n = b->rows.len;
    int rowid_col = t->ipk >= 0 ? t->ipk : cs.rowid_given ? t->ncols : -1;
    const bool nulls = t->origin && cons_nulls_default(&cs, b->rows.items, n, b->ins->conflict);
    if (!cold_insert_rows(db, t, b->rows.items, n, rowid_col, nulls, err)) return false;
    if (t->norowid && !find_labels(db, b, &cs, err)) return false;
    int64_t *rowids = arena_alloc(b->a, sizeof(int64_t) * (n + 1));
    bool *skip = arena_alloc(b->a, n + 1);
    /* (only REPLACE deletes rows) */
    const bool replaces = b->ins->conflict == OC_REPLACE || (b->ins->conflict == OC_NONE && t->conflicts);
    bool *gone = replaces ? flags_take(&db->flags, t->rows.len + 1) : NULL;
    Row **placed = arena_alloc(b->a, sizeof(Row *) * (n + 1));
    if (db->ret) cs.later = arena_alloc(b->a, n + 1);
    if (!cons_check(&cs, b->rows.items, rowids, n, gone, skip, b->ins->conflict, true, false, b->off, err)) {
        const bool notes = fk_noting(db);
        db->failed = is_constraint_error(err) ? cs.failed : OC_NONE;
        if (cs.done_rows && !t->norowid) db->last_insert_rowid = cs.done_rowid; /* (SQLite had stored those before) */
        if (db->failed == OC_FAIL) { /* the rows before the failing one stay */
            Row **old = take_replaced(t, &cs, b->rows.items, rowids, skip, cs.at, placed);
            for (size_t r = 0; r < cs.at; r++) {
                if (skip[r]) continue;
                if (!placed[r]) table_insert_rowid(t, b->rows.items[r], rowids[r]);
                if (notes) fk_row(db, t, NULL, placed[r] ? placed[r] : t->rows.items[t->rows.len - 1], NULL);
                note_stored(db, t, rowids[r]);
            }
            for (size_t i = 0; notes && i < cs.ngone; i++) fk_row(db, t, old[i], NULL, NULL);
            let_go(old, cs.ngone);
            if (cs.done_rows && t->fts && !t->partial) fts_index_get(t, &db->stmt_arena);
            db->partial |= cs.done_rows > 0;
            out->changes = (long long)cs.done_rows;
        }
        return false;
    }
    if (gone) {
        flags_unset(gone, cs.gone, cs.ngone);
        flags_give(&db->flags, gone);
    }
    bool late;
    if (!fk_rows_ok(db, t, b->rows.items, rowids, skip, n, NULL, &late, err)) {
        /* (but for a single row, SQLite looks when they are stored) */
        const bool single = !late && !replaces && b->ins->nrows == 1 && !b->ins->select && !b->ins->nups;
        for (size_t r = n; r-- > 0 && !single;) {
            if (skip[r]) continue;
            note_stored(db, t, rowids[r]);
            break;
        }
        return false;
    }
    const bool notes = fk_noting(db);
    Row **old = take_replaced(t, &cs, b->rows.items, rowids, skip, n, placed);
    /* changes = rows inserted, also new rows a later one replaced */
    const long long changes = (long long)cs.done_rows;
    RowBulk *bulk = n >= 256 ? &db->bulk : NULL; /* (many rows lie together, and most stay) */
    for (size_t r = 0; r < n; r++) {
        if (skip[r]) {
            if (!cs.later || !cs.later[r]) continue;
            Row *was = row_new(t, b->rows.items[r], rowids[r]);
            ret_add(db, was);
            row_unref(was);
            continue;
        }
        if (!placed[r]) table_insert_bulk(bulk, t, b->rows.items[r], rowids[r]);
        ret_add(db, placed[r] ? placed[r] : t->rows.items[t->rows.len - 1]);
        if (notes) fk_row(db, t, NULL, placed[r] ? placed[r] : t->rows.items[t->rows.len - 1], NULL);
        note_stored(db, t, rowids[r]);
    }
    for (size_t i = 0; notes && i < cs.ngone; i++) fk_row(db, t, old[i], NULL, NULL);
    let_go(old, cs.ngone);
    if (t->autoinc && cs.auto_max > t->last_rowid) t->last_rowid = cs.auto_max;
    /* keyword index: new rows are indexed now, not at the next query */
    if (t->fts && !t->partial) fts_index_get(t, &db->stmt_arena);
    out_changes(out, changes);
    return true;
}

bool insert_rowid(const InsertBuf *b, const Value *raw, const Value *full, int64_t *rowid) {
    const Table *t = b->t;
    bool known = false;
    for (int i = 0; i < b->ntarget; i++) {
        const int c = b->target[i];
        const Value v = c == t->ncols ? raw[t->ncols] : full[c];
        if ((c != t->ncols && c != t->ipk) || v.type != VT_INT) continue;
        known = true;
        *rowid = v.u.i;
    }
    return known;
}

/* INSERT … ON CONFLICT: row by row, each sees the rows before it: a row
 * that conflicts (on a clause's target, tried in order) is skipped (DO
 * NOTHING) or turns into an UPDATE of the row it meets (DO UPDATE, with
 * excluded.*); the others are inserted. All or nothing (a savepoint). */
bool insert_upsert(Db *db, InsertBuf *b, Output *out, DbError *err) {
    const Insert *ins = b->ins;
    Arena *a = b->a;
    const char *tname = arena_strndup(a, b->t->name, strlen(b->t->name)); /* (b->t may go: UPDATE triggers) */
    /* (a single row fails or not as a whole: nothing to undo, and no copy
     * of the table's row pointers for it) */
    for (int k = 0; k < ins->nups; k++) {
        if (!upsert_check(db, b->t, &ins->ups[k], err)) return false;
    }
    long long changes = 0;
    const bool cold = table_cold(b->t) && cold_write_few(db, b->t, b->rows.len); /* (exec_insert: upsert_stays_cold) */
    if (table_cold(b->t) && !cold) {
        if (!store_ready(db, b->t)) return no_table(db, 0, tname, b->off, "modified", err);
        b->t = table_for_write(db, b->t);
    }
    if (!cold && !has_triggers(db, b->t) && !fk_matters(db, b->t) && upsert_bulk(db, b, &changes, err)) {
        if (!err->set) out_changes(out, changes);
        return !err->set;
    }
    const bool undo = b->rows.len > 1 || cold;
    const int64_t top = b->t->last_rowid;
    if (undo) txn_stmt_begin(db);
    bool ok = true, stay = false; /* stay: FAIL keeps the rows before the failing one */
    Table *in = cold ? upsert_stand_in(db, b, tname, &ok, err) : NULL;
    TrigSet starts = {0};
    if (in && has_triggers(db, in)) ok = ok && trig_set_upserts(db, in, ins, &starts, err);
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
        for (int i = 0; ok && i < b->ntarget; i++) cs.rowid_given |= b->target[i] == t->ncols;
        ok = ok && cons_number_ok(&cs, full, b->off, err);
        int64_t rowid = 0;
        const bool rowid_known = ok && insert_rowid(b, raw, full, &rowid);
        /* excluded's rowid if the row brings none: the one it would get */
        const int64_t own = rowid_known ? rowid : table_top_rowid(t) < INT64_MAX ? table_top_rowid(t) + 1 : 1;
        /* NOT NULL and CHECK count before any conflict, as in SQLite */
        int checked = 1;
        if (ok) {
            if (t->ipk >= 0 && !rowid_known) {
                full[t->ipk] = v_int(own);
                ok = cons_late(&cs, full, own, b->off, err);
            }
            checked = ok ? cons_row_checks(&cs, full, own, ins->conflict, b->off, err) : 0;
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
        if (checked < 0) { /* (IGNORE) */
            if (t->autoinc && own > t->last_rowid) t->last_rowid = own; /* (the number is used up) */
            continue;
        }
        if (!hit) { /* no conflict: an ordinary insert of the raw row */
            InsertBuf ib = *b;
            ib.t = t;
            memset(&ib.rows, 0, sizeof ib.rows);
            vec_push(&ib.rows, raw);
            Output scratch;
            out_init(&scratch, NULL, true);
            ok = insert_store(db, &ib, &scratch, err);
            changes += scratch.changes;
            b->stored += scratch.changes;
            out_free(&scratch);
            vec_free(&ib.rows);
            stay = !ok && db->failed == OC_FAIL;
            continue;
        }
        if (t->autoinc && own > t->last_rowid) t->last_rowid = own; /* (here, too) */
        if (!u->do_update) continue; /* DO NOTHING */
        Value *nv = arena_alloc(a, sizeof(Value) * (size_t)(u->n + 1));
        bool apply;
        const Value *excl = insert_excluded(b, u, r, full, own, rowid_known, hit->rowid);
        UpsertRun *run = upsert_run(db, t, u, err);
        ok = run && upsert_values(run, hit->vals, hit->rowid, excl, own, nv, &apply, err);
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
        rid->name = OWN_ROWID;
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
        if (in && trig_any(&starts)) { /* (trig_insert gives one row at a time) */
            cold_write_done(db, in, true);
            in = NULL;
        }
        ok = exec_update(db, &up, b->off, &scratch, err);
        changes += scratch.changes;
        out_free(&scratch);
    }
    if (in && table_sort_pending()) db_sort_tables(db);
    if (in) cold_write_done(db, in, ok || stay);
    if (undo) {
        txn_stmt_end(db, ok || stay);
    } else if (!ok) { /* (the number was not used after all) */
        Table *t = db_table(db, tname);
        if (t && t->autoinc) t->last_rowid = top;
    }
    db->partial |= stay && changes > 0;
    if (ok) out_changes(out, changes);
    else out->changes = changes;
    return ok;
}

bool exec_insert(Db *db, Stmt *st, Output *out, DbError *err) {
    Insert *ins = st->insert;
    Arena *a = &db->stmt_arena;
    Table *t = table_def_in(db, ins->table, ins->schema);
    if (!t) return no_table(db, ins->schema, ins->table, ins->table_off, "modified", err);
    TrigSet trig = {0};
    const bool triggers = has_triggers(db, t);
    if (triggers && !trig_set(db, t, ST_INSERT, NULL, &trig, err)) return false;
    TrigSet updates = {0};
    if (triggers && !trig_set_upserts(db, t, ins, &updates, err)) return false;
    FkPlan fk;
    if (!fk_plan(db, t, ST_INSERT, NULL, NULL, ins->conflict, ins->table_off, &fk, err)) return false;
    if (!fk_parents_ok(db, t, !ins->batch && (ins->select || ins->nrows > 1 || trig_any(&trig)), ins->table_off, err)) return false;
    for (int k = 0; k < ins->nups && fk < FK_AFTER && ins->ups[k].do_update; k++) { /* (what its UPDATE is in for) */
        const Update u = {.table = ins->table, .cols = ins->ups[k].cols, .n = ins->ups[k].n};
        FkPlan then;
        if (!fk_plan(db, t, ST_UPDATE, &u, NULL, OC_ABORT, ins->table_off, &then, err)) return false;
        if (then >= FK_AFTER) fk = FK_BY_ROW;
    }
    const bool by_row = trig_any(&trig) || trig_any(&updates) || fk == FK_BY_ROW;
    if (t->view_sql) return trig_any(&trig) ? trig_view_insert(db, ins, &trig, st->off, out, err) : view_write_error(db, t, ins->table_off, err);
    if (ins->batch && (t->conflicts || triggers || fk > FK_BEFORE || fk_reads_itself(db, t))) return db_error(err, "internal_error", st->off, "one row at a time");
    if (is_fts_command(t, ins)) return fts_command(db, t, ins, out, err);
    const bool stays = ins->nups && !by_row && upsert_stays_cold(db, t, ins);
    if (!stays && (!by_row || !table_cold(t))) { /* (else as its rows ask for it: trigger_rows.c) */
        if (!store_ready(db, t)) return no_table(db, ins->schema, ins->table, ins->table_off, "modified", err);
        t = table_for_write(db, t);
    }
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
        if (target[i] < 0 && names_rowid(t, ins->cols[i])) {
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
    InsertBuf b = {.a = a, .t = t, .ins = ins, .target = target, .again = again, .ntarget = ntarget, .off = st->off, .as_given = shows_given(t, ins)};
    ByRow by;
    for (int k = 0; k < ins->nups && by_row && !b.by; k++) {
        bool subs = expr_has_subquery(ins->ups[k].where);
        for (int i = 0; i < ins->ups[k].n; i++) subs |= expr_has_subquery(ins->ups[k].exprs[i]);
        if (subs) by_row_begin(b.by = &by), by_row_with(db, &by);
    }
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
        const bool noted = !by_row && !fk_noting(db) && (fk == FK_AFTER || ((stays || (b.rows.len > 1 && (ins->nups || ins->conflict == OC_FAIL))) && fk_matters(db, t))); /* (stays: in a savepoint, too) */
        if (noted) { /* (the table is copied: its rows as they were stay) */
            const char *name = arena_strndup(a, t->name, strlen(t->name));
            fk_open(db);
            txn_stmt_begin(db);
            b.t = t = stays ? table_def_in(db, name, 0) : table_for_write(db, db_table(db, name));
        }
        ok = by_row          ? trig_insert(db, &b, &trig, out, err)
             : ins->nups     ? insert_upsert(db, &b, out, err)
                             : insert_store(db, &b, out, err);
        if (noted) ok = fk_end(db, ok, err);
    }
    if (ok && !ins->nups && b.rows.len && (!by_row || (t = table_def_in(db, ins->table, ins->schema)))) { /* (another version now) */
        bool vectors = false;
        for (int c = 0; c < t->ncols; c++) vectors |= t->cols[c].vec_dims > 0;
        if (t->fts && !db->hub && !out->more && !t->partial) vectors = fts_pairs_wanted(t, b.rows.len); /* (… or words) */
        if (vectors && !db->loaded) db->loaded = xstrndup(t->name, strlen(t->name)), db->loaded_rows = b.rows.len;
    }
    if (b.by) by_row_end(b.by);
    vec_free(&b.rows);
    vec_free(&b.given);
    return ok;
}
