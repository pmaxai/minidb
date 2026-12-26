/* DELETE and UPDATE, and what they share with INSERT. */
#include "xindex.h"
#include "dml.h"
#include "prep.h"
#include "colindex.h"
#include "keyidx.h"
#include "astwalk.h"
#include "cold_write.h"
#include "xvals.h"
#include "rows.h"
#include "store.h"
#include "temp.h"
#include "fkey.h"
#include "labels.h"
#include "trigger.h"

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
static bool index_there(Db *db, const char *name, uint32_t off, DbError *err) {
    if (!name || !*name || index_name_used(db, name)) return true;
    return db_error(err, "syntax_error", off, "no such index: %s", name);
}

/* Evaluates WHERE for the rows the scan's access path finds (rowid,
 * column index, ranges; else all rows): sel[position] for the rows it
 * keeps, and their positions (*order, *n of them, in the arena) in the
 * order the scan met them (an index's order when one narrows it: SQLite
 * updates rows in its plan's order; in_order: that shows, or decides what
 * happens). */
static bool match_rows(EvalCtx *ctx, const SourceList *sl, Expr *where, bool in_order, bool *sel, size_t *n, size_t **order,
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
            Value w;
            if (!eval_expr(ctx, where, &w)) {
                ok = false;
                break;
            }
            if (value_truth(w) != 1) continue;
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
static void in_table_order(Arena *a, size_t *pos, size_t n, size_t nrows) {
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

/* UPDATE … FROM: the table joined with the FROM items as a query,
 * SELECT t.rowid, <SET values> FROM t, <items> WHERE <where>; the last
 * row of each rowid gives its new values (as SQLite, which updates the
 * row once per row of the join).
 * Collected into map: rowid (8 bytes) -> Value[1 + n] in the arena. */
typedef struct FromSink {
    Arena *a;
    HashMap *map;    /* rowid -> values (a table not in rowid order) */
    const Table *t;  /* else: values by row position, found by binary search */
    Value **pre;
    int ncols;
} FromSink;

static bool from_begin(RowSink *k, int ncols, const char *const *names) {
    (void)names;
    ((FromSink *)k->ud)->ncols = ncols;
    return true;
}

static bool from_row(RowSink *k, const Value *vals) {
    FromSink *fs = k->ud;
    if (vals[0].type != VT_INT) return true;
    Value *copy = arena_alloc_raw(fs->a, sizeof(Value) * (size_t)fs->ncols); /* (a later row wins, as in SQLite) */
    for (int i = 0; i < fs->ncols; i++) copy[i] = value_copy(fs->a, vals[i]);
    if (fs->pre) {
        const int64_t rid = vals[0].u.i;
        size_t lo = 0, hi = fs->t->rows.len;
        while (lo < hi) {
            size_t mid = lo + (hi - lo) / 2;
            if (fs->t->rows.items[mid]->rowid < rid) lo = mid + 1;
            else hi = mid;
        }
        if (lo < fs->t->rows.len && fs->t->rows.items[lo]->rowid == rid) fs->pre[lo] = copy;
        return true;
    }
    hm_put(fs->map, (const char *)&vals[0].u.i, 8, copy);
    return true;
}

static bool update_from_values(Db *db, Update *u, Table *t, HashMap *map, Value **pre, DbError *err) {
    Arena *a = &db->stmt_arena;
    Select *q = arena_alloc(a, sizeof(Select));
    q->ncols = 1 + u->n;
    q->cols = arena_alloc(a, sizeof(ResultCol) * (size_t)(q->ncols + 1));
    Expr *rid = arena_alloc(a, sizeof(Expr));
    rid->kind = EX_COLUMN;
    rid->name = OWN_ROWID;
    rid->table = u->alias ? u->alias : t->name;
    rid->off = u->table_off;
    q->cols[0] = (ResultCol){rid, NULL, "rowid"};
    for (int i = 0; i < u->n; i++) q->cols[1 + i] = (ResultCol){u->exprs[i], NULL, u->cols[i]};
    const Select *f = u->from;
    q->nfrom = 1 + f->nfrom;
    q->from = arena_alloc(a, sizeof(FromItem) * (size_t)(q->nfrom + 1));
    q->from[0].name = t->name;
    q->from[0].off = u->table_off;
    q->from[0].alias = u->alias;
    q->from[0].real = true;
    memcpy(q->from + 1, f->from, sizeof(FromItem) * (size_t)f->nfrom);
    if (f->nfrom && !q->from[1].on && q->from[1].join == JOIN_INNER && !q->from[1].natural) {
        q->from[1].join = JOIN_CROSS; /* (the first item: as after a comma) */
        q->from[1].comma = true;
    }
    q->where = u->where;
    FromSink fs = {a, map, t, pre, 0};
    RowSink sink = {.begin = from_begin, .row = from_row, .ud = &fs, .err = err};
    return run_select(db, q, &sink, err, NULL);
}

static Expr **copy_exprs(Arena *a, Expr *const *e, int n) {
    Expr **c = arena_alloc(a, sizeof *c * (size_t)(n + 1));
    for (int i = 0; i < n; i++) {
        if (!copy_expr(a, e[i], &c[i])) return NULL;
    }
    return c;
}

/* UPDATE OR REPLACE t SET rowid = rowid + 1: as SQLite, the rows found are
 * taken by their rowids one after another. A row moved onto the rowid of a
 * later one (which REPLACE deletes) is there when that rowid's turn comes,
 * and is changed again. WITHOUT ROWID the same by the PRIMARY KEY: keys has
 * those of the rows. set: the SET expressions as parsed. */
static bool update_by_rowid(Db *db, const Update *u, Expr *const *set, const int64_t *rowids, Value *const *keys, size_t n, uint32_t off,
                            Output *out, DbError *err) {
    Arena *a = &db->stmt_arena;
    long long changes = 0;
    bool ok = true;
    txn_stmt_begin(db);
    for (size_t j = 0; j < n && ok; j++) {
        const Row *row = keys ? labels_row(db_table_in(db, u->table, u->schema), keys[j]) : NULL;
        if (keys && !row) continue;
        Update one = *u;
        one.exprs = copy_exprs(a, set, u->n);
        Expr *rid = arena_alloc(a, sizeof *rid), *key = arena_alloc(a, sizeof *key), *eq = arena_alloc(a, sizeof *eq);
        *rid = (Expr){.kind = EX_COLUMN, .name = OWN_ROWID, .off = off};
        *key = (Expr){.kind = EX_LITERAL, .lit = v_int(row ? row->rowid : rowids[j]), .off = off};
        *eq = (Expr){.kind = EX_BINARY, .op = OP_EQ, .a = rid, .b = key, .off = off};
        one.where = eq;
        Output scratch;
        out_init(&scratch, NULL, true);
        ok = update_rows(db, &one, off, &scratch, err);
        changes += scratch.changes;
        out_free(&scratch);
    }
    const bool stay = !ok && db->failed == OC_FAIL; /* (the rows before the failing one) */
    txn_stmt_end(db, ok || stay);
    db->partial |= stay && changes > 0;
    if (ok) out_changes(out, changes);
    else out->changes = changes;
    return ok;
}

/* The rows at positions pos[0..k) (ascending) go behind all others: only
 * the rows from there on may be out of order. */
static void rows_to_end(Table *t, const size_t *pos, size_t k) {
    Row **rows = t->rows.items, **moved = xmalloc(sizeof(Row *) * (k + 1));
    keys_settle(t);
    const size_t before = t->unsorted ? t->sorted_len : t->rows.len;
    size_t sorted = before;
    for (size_t i = 0; i < k && pos[i] < before; i++) sorted--;
    size_t o = 0, r = 0;
    for (size_t i = 0; i <= k; i++) {
        const size_t end = i < k ? pos[i] : t->rows.len;
        if (i < k) moved[i] = rows[pos[i]];
        if (o != r) memmove(rows + o, rows + r, sizeof(Row *) * (end - r));
        o += end - r;
        r = end + 1;
    }
    memcpy(rows + o, moved, sizeof(Row *) * k);
    free(moved);
    t->unsorted = false; /* (the length replaces the one before) */
    table_mark_unsorted(t, sorted);
}

/* The flags of an UPDATE's rows (order[0..n)) and of those its OR REPLACE
 * deletes are unset and given back. */
static void unflag(Db *db, bool *sel, const size_t *order, size_t n, bool *gone, const Cons *cs) {
    flags_unset(sel, order, n);
    flags_give(&db->flags, sel);
    flags_unset(gone, cs->gone, cs->ngone);
    flags_give(&db->flags, gone);
}

/* An UPDATE of a WITHOUT ROWID table: where the rows at order[0 … n) go whose
 * keys change (labels.h). False: none does. */
static bool new_labels(Table *t, const size_t *order, Value **vals, size_t n, const bool *changed, Cons *cs, Arena *a) {
    const TableKey *k = labels_key(t);
    bool any = false;
    for (int j = 0; j < k->n; j++) any |= changed[k->cols[j]];
    if (!any) return false;
    bool *moves = arena_alloc(a, n + 1);
    int64_t *labels = arena_alloc(a, sizeof *labels * (n + 1));
    any = false;
    for (size_t j = 0; j < n; j++) any |= moves[j] = labels_compare(t, k, t->rows.items[order[j]]->vals, vals[j]) != 0;
    if (!any) return false;
    LabelKeys *keys = arena_alloc(a, sizeof *keys);
    labels_find(t, vals, moves, n, false, labels, keys, a);
    if (!t->partial) cs->labels = keys; /* (else rows with these keys may be read yet) */
    for (size_t j = 0; j < n; j++) vals[j][t->ncols] = v_int(moves[j] ? labels[j] : t->rows.items[order[j]]->rowid);
    return true;
}

/* The rows live until the statement ends, wherever they go. */
static void rows_hold(Db *db, const Table *t, const size_t *order, size_t n) {
    Table *h = table_new("held");
    for (size_t j = 0; j < n; j++) {
        row_ref(t->rows.items[order[j]]);
        rows_push(h, t->rows.items[order[j]]);
    }
    vec_push(&db->temps, h);
}

bool sets_unique(Db *db, Table *t, const int *cols, int n) {
    bool yes = false;
    for (int i = 0; i < n; i++) {
        for (size_t k = 0; k < t->keys.len; k++) {
            for (int c = 0; c < t->keys.items[k].n; c++) {
                int kc = t->keys.items[k].cols[c];
                yes |= kc == cols[i] || (kc >= 0 && t->cols[kc].gen_sql);
            }
        }
    }
    int nxp;
    const XPath *xp = xpaths_of(db, t, &nxp); /* (and those of unique indexes on expressions, partial ones) */
    for (int x = 0; x < nxp; x++) {
        for (int c = 0; c < xp[x].nreads && xp[x].unique; c++) {
            yes |= t->cols[xp[x].reads[c]].gen_sql != NULL;
            for (int i = 0; i < n; i++) yes |= xp[x].reads[c] == cols[i];
        }
    }
    return yes;
}

bool update_rows(Db *db, Update *u, uint32_t stmt_off, Output *out, DbError *err) {
    Arena *a = &db->stmt_arena;
    SourceList sl;
    Source src;
    if (!single_source(db, u->table, u->schema, u->table_off, &sl, &src, err) || !index_there(db, u->indexed_by, u->indexed_by_off, err)) return false;
    if (u->alias) src.name = u->alias;
    src.indexed_by = u->indexed_by;
    Table *t = src.t;
    int *target = arena_alloc(a, sizeof(int) * (size_t)(u->n + 1));
    bool rowid_set = false;
    for (int i = 0; i < u->n; i++) {
        target[i] = table_find_column(t, u->cols[i]);
        /* SET rowid / oid / _rowid_: the INTEGER PRIMARY KEY, else the
         * rowid itself (slot ncols of the new values) */
        if (target[i] < 0 && names_rowid(t, u->cols[i]) && !t->fts) target[i] = t->ipk >= 0 ? t->ipk : t->ncols;
        if (target[i] >= 0 && (target[i] == t->ipk || target[i] == t->ncols)) rowid_set = true;
        if (target[i] < 0) {
            db_error(err, "no_such_column", u->col_offs[i], "no such column: %s", u->cols[i]);
            column_list_hint(err, t, u->cols[i]);
            return false;
        }
        if (target[i] < t->ncols && t->cols[target[i]].gen_sql) {
            return generated_write_error(t, target[i], u->col_offs[i], err);
        }
    }
    /* (the rowid's or its key's REPLACE: the SET expressions as parsed, for update_by_rowid) */
    const TableKey *own_key = t->norowid ? labels_key(t) : NULL;
    bool key_set = false;
    for (int i = 0; own_key && i < u->n; i++) {
        for (int j = 0; j < own_key->n; j++) key_set |= own_key->cols[j] == target[i];
    }
    const int own_conflict = own_key ? own_key->conflict : t->ipk_conflict;
    Expr **raw = (rowid_set || key_set) && !u->from && (u->conflict == OC_NONE ? own_conflict : u->conflict) == OC_REPLACE
                     ? copy_exprs(a, u->exprs, u->n) : NULL;
    const bool exprs = !u->from && !u->at; /* (else each row's values are there already) */
    for (int i = 0; i < u->n && exprs; i++) {
        if (!bind_expr(u->exprs[i], &sl, err)) return false;
    }
    const Expr *asked = exprs ? cold_write_asked(db, t, u->where) : NULL;
    if (exprs) u->where = costly_last(&db->stmt_arena, u->where);
    EvalCtx whole;
    eval_ctx_for(&whole, db, &sl, err);
    if (exprs && (!bind_expr(u->where, &sl, err) || !agg_check_where(NULL, u->where, err) || !where_fix(&whole, &u->where))) return false;
    /* UPDATE … FROM: the new values of the rows the join reaches, first */
    HashMap from_vals;
    Value **from_pre = NULL; /* (rows in rowid order: values by position) */
    if (u->from) {
        hm_init(&from_vals, false);
        bool sorted = !t->unsorted && !table_cold(t) && !t->origin; /* (a stand-in has no rows yet) */
        if (sorted) from_pre = arena_alloc(a, sizeof(Value *) * (t->rows.len + 1));
        bool ok = update_from_values(db, u, t, &from_vals, from_pre, err);
        if (!ok) {
            hm_free(&from_vals);
            return false;
        }
    }
    Expr *where = u->from ? NULL : u->where;
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, &sl, err);
    const bool keyed = t->origin && (rowid_set || sets_unique(db, t, target, u->n)); /* (the rows its new keys may meet come later) */
    if (keyed && t->unsorted) db_sort_tables(db);
    if (key_set && t->unsorted) table_sort_rows(t); /* (new labels need the order: before the positions are known) */
    bool ok_cold = u->from ? cold_write_ids(db, t, &from_vals, false, err) : cold_write_rows(t, &sl, where, asked, &ctx, !where);
    if (!ok_cold) {
        if (u->from) hm_free(&from_vals);
        return false;
    }
    uint64_t v_start = t->version; /* (the indexes and key lookups right now follow the change) */
    bool *sel = flags_take(&db->flags, t->rows.len + 1);
    size_t n = 0, *order;
    const int *key = NULL;
    int nkey = 0;
    Value **pre = NULL; /* UPDATE … FROM: per selected row, its values from the join */
    if (u->from) {
        order = arena_alloc_raw(a, sizeof(size_t) * (t->rows.len + 1));
        pre = from_pre ? from_pre : arena_alloc(a, sizeof(Value *) * (t->rows.len + 1));
        for (size_t r = 0; r < t->rows.len; r++) {
            void *v = from_pre ? from_pre[r] : NULL;
            int64_t rid = t->rows.items[r]->rowid;
            if (!from_pre && !hm_get(&from_vals, (const char *)&rid, 8, &v)) continue;
            if (!v) continue;
            sel[r] = true;
            pre[r] = v;
            order[n++] = r;
        }
        hm_free(&from_vals);
    } else if (u->at) {
        n = u->nat;
        order = u->at;
        for (size_t x = 0; x < n; x++) sel[order[x]] = true;
    } else {
        bool by_expr = false;
        bool in_order = u->conflict == OC_IGNORE || u->conflict == OC_FAIL;
        /* (which rows a subquery in SET sees changed, and whether two meet in a unique column) */
        for (int i = 0; i < u->n && t->rows.len < LARGE_TABLE_ROWS && !in_order; i++) in_order = expr_has_subquery(u->exprs[i]);
        in_order = in_order || (t->rows.len < LARGE_TABLE_ROWS && sets_unique(db, t, target, u->n));
        if (!match_rows(&ctx, &sl, u->where, in_order, sel, &n, &order, &key, &nkey, &by_expr) || !check_unrun(&ctx, u->where)) return false;
        if (in_order && !by_expr) change_order(&ctx, &sl, u->where, order, n, &key, &nkey);
    }
    /* SQLite updates in its scan's order in one pass, but collects the
     * rowids first (and then goes in rowid order) when the scan's index
     * holds a changed column, WHERE has a subquery, the rowid changes,
     * OR REPLACE may delete rows or there is a RETURNING */
    bool two_pass = db->ret || rowid_set || key_set || u->conflict == OC_REPLACE || (!u->from && expr_has_subquery(u->where));
    for (size_t k = 0; t->conflicts && u->conflict == OC_NONE && k < t->keys.len; k++) {
        const TableKey *own = &t->keys.items[k]; /* (UNIQUE … ON CONFLICT REPLACE) */
        for (int i = 0; own->conflict == OC_REPLACE && i < u->n; i++) {
            for (int j = 0; j < own->n; j++) two_pass |= own->cols[j] == target[i];
        }
    }
    for (int k = 0; k < nkey && !two_pass; k++) {
        for (int i = 0; i < u->n; i++) two_pass |= key[k] == target[i];
    }
    if (two_pass) in_table_order(a, order, n, t->rows.len);
    db->rows_first = two_pass;
    /* embed() texts of the SET expressions computed together first */
    const bool plain = exprs && update_is_plain(db, u, t, target, n);
    if (n >= 2 && exprs && !plain) {
        EmbedBatch eb = {0};
        for (size_t x = 0; x < n; x++) {
            ctx.row = t->rows.items[order[x]]->vals;
            ctx.rowid = t->rows.items[order[x]]->rowid;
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
    bool *sets = arena_alloc(a, (size_t)t->ncols + 1);
    for (int i = 0; i < u->n; i++) sets[target[i]] = true;
    for (int c = 0; c < t->ncols; c++) sets[c] = sets[c] || t->cols[c].gen_sql;
    const bool progressive = exprs && n > 1 && set_reads_changes(&ctx, u, t, sets);
    if (err->set) return false;
    const bool memo = db->memo, steady = db->steady;
    db->memo = memo || !progressive;
    db->steady = true;
    if (plain && !progressive) {
        const bool ok = update_plain(db, u, t, &sl, &ctx, target, order, n, stmt_off, err);
        db->memo = memo;
        db->steady = steady;
        if (!ok) return false;
        flags_unset(sel, order, n);
        flags_give(&db->flags, sel);
        out_changes(out, (long long)n);
        return true;
    }
    db->changing = progressive ? t : NULL;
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
            if (pre) {
                v = pre[r][1 + i];
            } else if (u->at) {
                v = u->to[x][i];
            } else if (!eval_expr(&ctx, u->exprs[i], &v)) {
                vals_ok = false;
                break;
            }
            if (target[i] == t->ncols) {
                nv[t->ncols] = apply_affinity(a, v, AFF_INTEGER);
                continue;
            }
            if (!convert_for_column(a, t, target[i], v, &nv[target[i]], err, u->exprs[i]->off)) {
                vals_ok = false;
            }
        }
        if (!vals_ok) break;
        vals[j++] = nv;
        /* (values read from rows standing in now: copied, those rows go) */
        for (int i = 0; i < u->n && progressive; i++) nv[target[i]] = value_copy(a, nv[target[i]]);
        if (progressive && x + 1 < n) { /* the new row stands in until the checks */
            int64_t rid = nv[t->ncols].type == VT_INT ? nv[t->ncols].u.i : row->rowid;
            if (t->ipk >= 0 && nv[t->ipk].type == VT_INT) rid = nv[t->ipk].u.i;
            stand_in(t, old_rows, sets, r, row_new(t, nv, rid));
        }
    }
    db->memo = memo;
    db->steady = steady;
    db->changing = NULL;
    if (progressive) {
        stand_back(t, old_rows, sets, order, n, a, v_start);
        v_start = t->version;
        ctx.row = NULL;
    }
    if (!vals_ok) return false;
    for (int i = 0; i < u->n && exprs; i++) {
        if (!check_unrun(&ctx, u->exprs[i])) return false;
    }
    int64_t *rowids = arena_alloc(a, sizeof(int64_t) * (n + 1));
    for (j = 0; j < n; j++) rowids[j] = t->rows.items[order[j]]->rowid;
    /* rows are checked one by one, in the scan's order (see
     * Cons.src_rows); gone also collects the rows an OR REPLACE deletes,
     * skip the new rows not written */
    size_t *src_rows = order;
    bool *skip = arena_alloc(a, n + 1);
    OnConflict oc = (OnConflict)u->conflict;
    Cons cs;
    if (!cons_prepare(db, t, &sl, &cs, err)) return false;
    for (int i = 0; i < u->n; i++) cs.rowid_given |= target[i] == t->ncols;
    if (db->ret) cs.later = arena_alloc(a, n + 1);
    /* generated columns reading a changed column (each after the ones it
     * reads itself) */
    bool *changed = arena_alloc(a, (size_t)t->ncols + 1);
    for (int i = 0; i < u->n; i++) changed[target[i]] = true;
    for (int g = 0; g < cs.ngens; g++) {
        const int c = cs.gen_order[g];
        if (!cons_gen_reads(&cs, c, changed)) continue;
        changed[c] = true;
        if (n && !cons_model_ok(t, c, stmt_off, err)) return false;
        cons_embed_prefetch(&cs, c, vals, rowids, n);
        for (j = 0; j < n; j++) {
            Value v;
            int64_t rowid = t->ipk >= 0 && vals[j][t->ipk].type == VT_INT ? vals[j][t->ipk].u.i : rowids[j];
            if (!cons_generated(&cs, c, vals[j], rowid, &v)) return false;
            if (!convert_for_column(a, t, c, v, &vals[j][c], err, stmt_off)) return false;
        }
    }
    if (t->norowid && !cons_key_defaults(&cs, vals, n, labels_key(t), oc, stmt_off, err)) return false;
    if (t->norowid && new_labels(t, order, vals, n, changed, &cs, a)) {
        rowid_set = cs.rowid_given = changed[t->ncols] = true;
        v_start = t->version; /* (all rows may have new labels: what was made from the old ones does not follow) */
        for (j = 0; j < n; j++) rowids[j] = t->rows.items[order[j]]->rowid;
    }
    if (keyed && t->partial) {
        flags_unset(sel, order, n);
        flags_give(&db->flags, sel);
        rows_hold(db, t, order, n); /* (the values may lie in them) */
        if (!cold_update_rows(db, t, vals, n, changed, cons_nulls_default(&cs, vals, n, oc), err)) return false;
        for (j = 0; j < n; j++) order[j] = (size_t)rowid_position(t, rowids[j]);
        sel = flags_take(&db->flags, t->rows.len + 1);
        for (j = 0; j < n; j++) sel[order[j]] = true;
        v_start = t->version;
    }
    bool *gone = flags_take(&db->flags, t->rows.len + 1);
    cs.src_rows = src_rows;
    cs.changed = changed;
    size_t keep = n; /* OR FAIL: the rows updated before the failing one stay */
    if (!cons_check(&cs, vals, rowids, n, gone, skip, oc, false, rowid_set, stmt_off, err)) {
        if (!is_constraint_error(err)) return false;
        db->failed = cs.failed;
        if (cs.failed != OC_FAIL || cs.done_rows == 0) return false;
        keep = cs.at;
        gone[order[keep]] = false;
        db->partial = true;
    }
    if (cs.taken && raw) {
        Value **keys = own_key ? arena_alloc(a, sizeof *keys * (n + 1)) : NULL;
        for (j = 0; j < n; j++) {
            const Row *row = t->rows.items[order[j]];
            rowids[j] = row->rowid;
            if (!own_key) continue;
            keys[j] = arena_alloc(a, sizeof(Value) * (size_t)(t->ncols + 1));
            for (int c = 0; c < own_key->n; c++) keys[j][own_key->cols[c]] = value_copy(a, row->vals[own_key->cols[c]]);
        }
        flags_unset(gone, order, n);
        unflag(db, sel, order, n, gone, &cs);
        return update_by_rowid(db, u, raw, rowids, keys, n, stmt_off, out, err);
    }
    bool late;
    if (!db->partial && !fk_rows_ok(db, t, vals, rowids, skip, n, changed, &late, err)) return false;
    const bool notes = fk_noting(db);
    Row **fresh = arena_alloc(a, sizeof(Row *) * (n + 1));
    for (j = 0; j < keep; j++) fresh[j] = skip[j] ? NULL : row_new(t, vals[j], rowids[j]);
    Row **later = cs.later ? arena_alloc(a, sizeof(Row *) * (n + 1)) : NULL; /* (as they were, for RETURNING) */
    for (j = 0; j < keep && later; j++) later[j] = cs.later[j] ? row_new(t, vals[j], rowids[j]) : NULL;
    bool deleted = false;
    size_t o = 0;
    if (n) rows_own(t);
    /* rows without a new version: IGNORE left them (and FAIL never came to
     * them), or REPLACE deleted them */
    bool *stays = arena_alloc(a, n + 1);
    for (j = 0; j < n; j++) stays[j] = !fresh[j] && !gone[order[j]];
    for (j = 0; j < n; j++) gone[order[j]] = false; /* (their old versions) */
    bool in_place = true;
    for (size_t i = 0; i < cs.ngone && in_place; i++) in_place = !gone[cs.gone[i]];
    for (j = 0; j < n && in_place; j++) in_place = fresh[j] || stays[j];
    /* the keys of unique indexes on expressions / partial ones follow the
     * replaced rows (no pass over the others): the old ones out while the
     * old rows live */
    bool xmove = in_place && cs.nxkeys && !rowid_set;
    if (in_place && t->nkeyidx) {
        Row **olds = arena_alloc_raw(a, sizeof(Row *) * (keep + 1));
        for (j = 0; j < keep; j++) olds[j] = t->rows.items[order[j]];
        keys_out(t, v_start, order, olds, fresh, keep);
        if (xmove) xkeys_rows_out(&cs.ctx, cs.xkeys, cs.nxkeys, t, v_start, olds, fresh, keep);
    }
    const bool note = in_place && !rowid_set && keep <= NOTES_MOST;
    for (j = 0; j < keep && in_place; j++) { /* no row is deleted (as nearly always) */
        Row *row = t->rows.items[order[j]];
        if (!fresh[j]) continue;
        if (notes) fk_row(db, t, row, fresh[j], changed);
        table_log(t, row->rowid);
        if (note) notes_row(t, row->rowid);
        if (fresh[j]->rowid != row->rowid) table_log(t, fresh[j]->rowid);
        rows_gone(t, row);
        rows_put(t, fresh[j]);
        rows_set(t, order[j], fresh[j]);
    }
    if (n && (!in_place || rowid_set)) rows_writable(t); /* (more moves below) */
    if (in_place) o = t->rows.len;
    size_t *jof = in_place ? NULL : arena_alloc_raw(a, sizeof(size_t) * (t->rows.len + 1)); /* position → its j */
    for (j = 0; j < n && jof; j++) jof[order[j]] = j;
    for (size_t r = 0; r < t->rows.len && !in_place; r++) {
        Row *row = t->rows.items[r];
        if (sel[r]) {
            Row *nr = fresh[jof[r]];
            if (notes && (nr || !stays[jof[r]])) fk_row(db, t, row, nr, changed);
            if (nr) {
                table_log(t, row->rowid);
                if (nr->rowid != row->rowid) table_log(t, nr->rowid);
                rows_gone(t, row);
                rows_put(t, nr);
                t->rows.items[o++] = nr;
            } else if (stays[jof[r]]) {
                t->rows.items[o++] = row;
            } else {
                table_log(t, row->rowid);
                rows_gone(t, row); /* OR REPLACE: deleted by a later row */
                deleted = true;
            }
        } else if (gone[r]) {
            if (notes) fk_row(db, t, row, NULL, NULL);
            table_log(t, row->rowid);
            rows_gone(t, row); /* OR REPLACE deleted it */
            deleted = true;
        } else {
            t->rows.items[o++] = row;
        }
    }
    t->rows.len = o;
    if (rowid_set) table_touch(t);
    else if (note) table_touch_noted(t);
    else table_touch_ordered(t);
    if (in_place && !rowid_set) colidx_changed(t, v_start, changed, order, fresh, keep);
    if (in_place) keys_in(t, v_start, order, fresh, keep);
    if (xmove) xkeys_rows_in(&cs.ctx, cs.xkeys, cs.nxkeys, t, v_start, fresh, keep);
    for (j = 0; j < keep; j++) { /* (in update order) */
        if (fresh[j]) db->stored_rowid = fresh[j]->rowid;
        ret_add(db, later && later[j] ? later[j] : fresh[j]);
        if (later && later[j]) row_unref(later[j]);
    }
    if (rowid_set) {
        const bool few = in_place && keep == n && n * 16 < t->rows.len;
        if (few) rows_to_end(t, order, n); /* (the statement's end merges them in) */
        else table_mark_unsorted(t, 0);
    }
    unflag(db, sel, order, n, gone, &cs);
    n = cs.done_rows;
    if (rowid_set || deleted) table_reset_last_rowid(t);
    out->changes = (long long)n;
    if (db->partial) return false; /* (OR FAIL: the error stands) */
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
