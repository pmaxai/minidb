/* DELETE, what it shares with UPDATE (dml_change.c) and INSERT, and how
 * UPDATE and DELETE begin: by rows, with triggers, with foreign keys. */
#include "dml.h"
#include "cold_write.h"
#include "colindex.h"
#include "fkey.h"
#include "keyidx.h"
#include "rows.h"
#include "store.h"
#include "temp.h"
#include "trigger.h"
#include "xvals.h"

#include <stdlib.h>
#include <string.h>

bool is_constraint_error(const DbError *err) {
    return err->set && strstr(err->message, "constraint failed") != NULL;
}

/* A STRICT column's check of a value after its affinity (SQLite's
 * messages). */
static bool strict_ok(const Table *t, const Column *c, Value v, DbError *err) {
    if (v.type == VT_NULL || c->strict == 'a') return true;
    bool ok = c->strict == 'i' ? v.type == VT_INT : c->strict == 'r' ? v.type == VT_REAL || v.type == VT_INT
              : c->strict == 't' ? v.type == VT_TEXT : v.type == VT_BLOB;
    if (ok) return true;
    const char *vt = v.type == VT_INT ? "INT" : v.type == VT_REAL ? "REAL" : v.type == VT_TEXT ? "TEXT" : v.type == VT_BLOB ? "BLOB" : "VECTOR";
    char ty[32];
    size_t n = strlen(c->decl_type ? c->decl_type : "");
    if (n >= sizeof ty) n = sizeof ty - 1;
    for (size_t i = 0; i < n; i++) ty[i] = (char)(c->decl_type[i] >= 'a' && c->decl_type[i] <= 'z' ? c->decl_type[i] - 32 : c->decl_type[i]);
    ty[n] = 0;
    db_error(err, "check_violation", ERR_AT_STATEMENT, "cannot store %s value in %s column %s.%s", vt, ty, t->name, c->name);
    db_error_hint(err, "%s is a STRICT table: column %s takes %s values (or NULL)", t->name, c->name, ty);
    return false;
}

bool convert_for_column(Arena *a, const Table *t, int col, Value v, Value *out, DbError *err, uint32_t off) {
    const Column *c = &t->cols[col];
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
    if (c->strict == 'r' && out->type == VT_INT) *out = v_real((double)out->u.i); /* (REAL: integers stored as reals) */
    return !c->strict || strict_ok(t, c, *out, err);
}

bool single_source(Db *db, const char *name, char schema, uint32_t off, SourceList *sl, Source *src, DbError *err) {
    Table *t = db_table_in(db, name, schema);
    if (!t) return no_table(db, schema, name, off, "modified", err);
    if (t->view_sql) return view_write_error(db, t, off, err);
    t = table_for_write(db, t);
    memset(src, 0, sizeof *src);
    src->t = t;
    src->name = t->name;
    sl->src = src;
    sl->n = 1;
    sl->width = t->ncols + 1;
    return true;
}

/* INDEXED BY name. */
bool index_there(Db *db, const char *name, uint32_t off, DbError *err) {
    if (!name || !*name || index_name_used(db, name)) return true;
    return db_error(err, "syntax_error", off, "no such index: %s", name);
}

/* Evaluates WHERE for the rows the scan's access path finds (rowid,
 * column index, ranges; else all rows): sel[position] for the rows it
 * keeps, and their positions (*order, *n of them, in the arena) in the
 * order the scan met them (an index's order when one narrows it: SQLite
 * updates rows in its plan's order; in_order: that shows, or decides what
 * happens). */
bool match_rows(EvalCtx *ctx, const SourceList *sl, Expr *where, bool in_order, bool *sel, size_t *n, size_t **order,
                       const int **key, int *nkey, bool *by_expr) {
    size_t cap = 16;
    *n = 0;
    *order = arena_alloc_raw(ctx->arena, sizeof **order * cap);
    Scan sc;
    scan_init(&sc, sl, NULL, ctx);
    sc.in_order = in_order;
    scan_narrow(&sc, where);
    if (key) { /* (the columns the index used is made of) */
        *key = !sc.ix ? NULL : sc.xp ? sc.xp->reads : sc.ix_key;
        *nkey = !sc.ix ? 0 : sc.xp ? sc.xp->nreads : sc.ix_nkey;
        *by_expr = sc.ix && sc.xp && sc.xp->x;
    }
    Db *db = ctx->db;
    const bool memo = db->memo;
    db->memo = true; /* (nothing changes while the rows are looked for) */
    bool ok = true;
    while (scan_next(&sc, &ok)) {
        if (where) {
            bool yes;
            if (!eval_test(ctx, where, false, &yes)) {
                ok = false;
                break;
            }
            if (!yes) continue;
        }
        if (sel[sc.cur]) continue;
        if (*n == cap) {
            *order = arena_realloc(ctx->arena, *order, sizeof **order * cap, sizeof **order * cap * 4);
            cap *= 4;
        }
        (*order)[(*n)++] = sc.cur;
        sel[sc.cur] = true;
    }
    db->memo = memo;
    return ok;
}

static int by_position(const void *a, const void *b) {
    const size_t x = *(const size_t *)a, y = *(const size_t *)b;
    return (x > y) - (x < y);
}

/* The n positions in pos, of nrows, ascending. */
void in_table_order(Arena *a, size_t *pos, size_t n, size_t nrows) {
    if (n * 16 < nrows) {
        qsort(pos, n, sizeof *pos, by_position);
        return;
    }
    size_t x = 0;
    bool *set = arena_alloc(a, nrows + 1);
    for (size_t i = 0; i < n; i++) set[pos[i]] = true;
    for (size_t r = 0; r < nrows; r++) {
        if (set[r]) pos[x++] = r;
    }
}

bool delete_rows(Db *db, Delete *d, Output *out, DbError *err) {
    SourceList sl;
    Source src;
    if (!single_source(db, d->table, d->schema, d->table_off, &sl, &src, err) || !index_there(db, d->indexed_by, d->indexed_by_off, err)) return false;
    if (d->alias) src.name = d->alias;
    src.indexed_by = d->indexed_by;
    Table *t = src.t;
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, &sl, err);
    const Expr *asked = cold_write_asked(db, t, d->where);
    d->where = costly_last(ctx.arena, d->where);
    if (!bind_expr(d->where, &sl, err) || !agg_check_where(NULL, d->where, err) || !where_fix(&ctx, &d->where)) return false;
    uint64_t all = !d->where && !db->ret && !fk_matters(db, t) ? cold_delete_all(t) : 0;
    if (all) {
        out_changes(out, (long long)all);
        return true;
    }
    if (!cold_write_rows(t, &sl, d->where, asked, &ctx, !d->where)) return false;
    const uint64_t v_start = t->version;
    const size_t old_len = t->rows.len;
    bool *del = flags_take(&db->flags, old_len + 1);
    size_t n, *pos;
    if (d->at) n = d->nat, pos = d->at;
    else if (!match_rows(&ctx, &sl, d->where, db->ret != NULL, del, &n, &pos, NULL, NULL, NULL) || !check_unrun(&ctx, d->where)) return false;
    if (!d->at) flags_unset(del, pos, n);
    flags_give(&db->flags, del);
    if (n) {
        in_table_order(ctx.arena, pos, n, old_len);
        if (!fk_deletes_ok(db, t, pos, n, err)) return false;
        const bool notes = fk_noting(db);
        rows_own(t);
        const bool follow = t->nkeyidx && (n <= 64 || n * 16 < old_len); /* (else: the key lookups are made again) */
        const bool note = n <= NOTES_MOST;
        if (follow) {
            Row **old = arena_alloc_raw(&db->stmt_arena, sizeof *old * n);
            for (size_t k = 0; k < n; k++) old[k] = t->rows.items[pos[k]];
            keys_deleted(t, v_start, pos, old, n);
        }
        for (size_t k = 0; k < n; k++) {
            Row *row = t->rows.items[pos[k]];
            ret_add(db, row);
            if (notes) fk_row(db, t, row, NULL, NULL);
            table_log(t, row->rowid);
            if (note) notes_row(t, row->rowid);
            rows_gone(t, row);
        }
        rows_remove(t, pos, n);
        if (note) table_touch_noted(t);
        else table_touch_ordered(t);
        if (follow) keys_carry(t, v_start);
        table_reset_last_rowid(t); /* SQLite: next rowid = largest + 1 */
        colidx_deleted(t, v_start, old_len, pos, n);
    }
    out_changes(out, (long long)n);
    return true;
}

/* A statement whose keys are looked at when it is over (fkey.h). */
static bool noted(Db *db, Update *u, uint32_t off, Delete *d, FkPlan fk, Output *out, DbError *err) {
    const bool own = !fk_noting(db); /* (else: in one that is) */
    if (own) {
        fk_open(db);
        txn_stmt_begin(db);
    }
    Table *cold = cold_write_noted(db);
    bool ok = u ? update_rows(db, u, off, out, err) : delete_rows(db, d, out, err);
    if (cold) cold_write_done(db, cold, ok);
    if (fk == FK_SETS) ok = ok && fk_actions(db, true, err);
    return own ? fk_end(db, ok, err) : ok;
}

bool exec_update(Db *db, Update *u, uint32_t stmt_off, Output *out, DbError *err) {
    const Table *t = table_def_in(db, u->table, u->schema); /* (read when rows are looked for, if at all) */
    TrigSet s = {0};
    if (t && has_triggers(db, t) && !trig_set(db, t, ST_UPDATE, u, &s, err)) return false;
    FkPlan fk;
    if (!fk_plan(db, t, ST_UPDATE, u, u->where, (OnConflict)u->conflict, u->table_off, &fk, err)) return false;
    if (trig_any(&s) && t->view_sql) return trig_view_update(db, u, &s, stmt_off, out, err);
    if (trig_any(&s) || fk == FK_BY_ROW) return trig_update(db, u, &s, stmt_off, out, err);
    if (fk < FK_AFTER && !(fk == FK_BEFORE && u->conflict == OC_FAIL)) return update_rows(db, u, stmt_off, out, err); /* (FAIL: some rows may stay) */
    return noted(db, u, stmt_off, NULL, fk, out, err);
}

static bool delete_with(Db *db, Delete *d, FkPlan fk, Output *out, DbError *err) {
    if (fk == FK_BY_ROW) return trig_delete(db, d, &(TrigSet){0}, out, err);
    return fk < FK_AFTER ? delete_rows(db, d, out, err) : noted(db, NULL, 0, d, fk, out, err);
}

bool exec_delete(Db *db, Delete *d, Output *out, DbError *err) {
    const Table *t = table_def_in(db, d->table, d->schema);
    TrigSet s = {0};
    if (t && has_triggers(db, t) && !trig_set(db, t, ST_DELETE, NULL, &s, err)) return false;
    FkPlan fk;
    if (!fk_plan(db, t, ST_DELETE, NULL, d->where, OC_NONE, d->table_off, &fk, err)) return false;
    if (!trig_any(&s)) return delete_with(db, d, fk, out, err);
    return t->view_sql ? trig_view_delete(db, d, &s, out, err) : trig_delete(db, d, &s, out, err);
}

bool delete_quietly(Db *db, Delete *d, long long *changes, DbError *err) {
    FkPlan fk;
    if (!fk_plan(db, db_table(db, d->table), ST_DELETE, NULL, NULL, OC_NONE, d->table_off, &fk, err)) return false;
    Output count;
    out_init(&count, NULL, true);
    const bool ok = delete_with(db, d, fk == FK_BEFORE ? FK_AFTER : fk, &count, err);
    *changes = count.changes;
    out_free(&count);
    return ok;
}
