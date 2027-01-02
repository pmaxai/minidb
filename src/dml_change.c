/* UPDATE. */
#include "dml.h"
#include "ast_copy.h"
#include "astwalk.h"
#include "byrow.h"
#include "cold_write.h"
#include "colindex.h"
#include "fkey.h"
#include "keyidx.h"
#include "labels.h"
#include "rows.h"
#include "store.h"
#include "trigger.h"
#include "xindex.h"
#include "xvals.h"

#include <stdlib.h>
#include <string.h>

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
    for (int i = 0; i < n; i++) c[i] = ast_copy_expr(a, e[i], NULL, NULL);
    return c;
}

/* The rows that an UPDATE found, if it may have to change them one by one.
 * All their new values are made first and checked together, which is not the
 * same as SQLite's one row after another where
 * - OR REPLACE moves a row onto the key of a later one (SET id = id + 1),
 *   which is deleted by that: when its turn comes, the moved row is there,
 *   and is changed again;
 * - subqueries in SET read the table, and a row that IGNORE left or REPLACE
 *   deleted is not to be seen as changed. */
typedef struct Turns {
    ByRow by;              /* a subquery that depends on no row runs once, others see the rows changed so far */
    bool may;              /* it may have to (not any more once something is stored) */
    Expr **raw;            /* the SET expressions as parsed, or (UPDATE … FROM, whose join runs before the first change) */
    Value **vals;          /* … each row's values for them */
    bool reads;            /* subqueries among them */
    size_t n;              /* the rows, in order: */
    int64_t *rowids;
    Value **keys;          /* WITHOUT ROWID: by the PRIMARY KEY, else NULL */
    const bool *sel, *gone; /* row flags that it holds */
} Turns;

static void turns_set(Turns *w, const Table *t, const TableKey *key, const size_t *order, size_t n, Arena *a) {
    w->n = n;
    w->rowids = arena_alloc(a, sizeof *w->rowids * (n + 1));
    w->keys = key ? arena_alloc(a, sizeof *w->keys * (n + 1)) : NULL;
    for (size_t j = 0; j < n; j++) {
        const Row *row = t->rows.items[order[j]];
        w->rowids[j] = row->rowid;
        if (!key) continue;
        w->keys[j] = arena_alloc(a, sizeof(Value) * (size_t)(t->ncols + 1));
        for (int c = 0; c < key->n; c++) w->keys[j][key->cols[c]] = value_copy(a, row->vals[key->cols[c]]);
    }
}

/* vals as u's SET expressions. */
static Expr **literals(Arena *a, const Update *u, const Value *vals) {
    Expr **c = arena_alloc(a, sizeof *c * (size_t)(u->n + 1)), *e = arena_alloc(a, sizeof *e * (size_t)(u->n + 1));
    for (int i = 0; i < u->n; i++) {
        e[i] = (Expr){.kind = EX_LITERAL, .lit = vals[i], .off = u->exprs[i]->off};
        c[i] = &e[i];
    }
    return c;
}

static bool update_in_turn(Db *db, const Update *u, const Turns *w, uint32_t off, Output *out, DbError *err) {
    Arena *a = &db->stmt_arena;
    long long changes = 0;
    bool ok = true;
    txn_stmt_begin(db);
    for (size_t j = 0; j < w->n && ok; j++) {
        if (w->reads && table_sort_pending()) db_sort_tables(db); /* (they see the rows in order) */
        const Row *row = w->keys ? labels_row(db_table_in(db, u->table, u->schema), w->keys[j]) : NULL;
        if (w->keys && !row) continue;
        Update one = *u;
        one.exprs = w->vals ? literals(a, u, w->vals[j]) : copy_exprs(a, w->raw, u->n);
        one.from = NULL;
        Expr *rid = arena_alloc(a, sizeof *rid), *key = arena_alloc(a, sizeof *key), *eq = arena_alloc(a, sizeof *eq);
        *rid = (Expr){.kind = EX_COLUMN, .name = OWN_ROWID, .off = off};
        *key = (Expr){.kind = EX_LITERAL, .lit = v_int(row ? row->rowid : w->rowids[j]), .off = off};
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

/* The columns an UPDATE changes: those it sets, and the generated ones that
 * read one of them. NULL: *err. */
static const bool *columns_changed(Db *db, Table *t, const SourceList *sl, const int *target, int n, DbError *err) {
    bool *set = arena_alloc(&db->stmt_arena, (size_t)t->ncols + 1), any = false;
    for (int i = 0; i < n; i++) set[target[i]] = true;
    for (int c = 0; c < t->ncols; c++) any |= t->cols[c].gen_sql != NULL;
    Cons cs;
    if (any && !cons_prepare(db, t, sl, &cs, err)) return NULL;
    for (int g = 0; any && g < cs.ngens; g++) set[cs.gen_order[g]] |= cons_gen_reads(&cs, cs.gen_order[g], set);
    return set;
}

static bool update_found(Db *db, Update *u, uint32_t stmt_off, Output *out, Turns *w, DbError *err);

bool update_rows(Db *db, Update *u, uint32_t stmt_off, Output *out, DbError *err) {
    Turns w = {0};
    const OnConflict failed = db->failed;
    bool ok = update_found(db, u, stmt_off, out, &w, err);
    if (!ok && w.may && w.n > 1 && (is_constraint_error(err) || (err->set && strcmp(err->message, "datatype mismatch") == 0))) {
        /* (the row it failed on may be another one when its turn comes) */
        flags_drop(&db->flags, w.sel);
        flags_drop(&db->flags, w.gone);
        db->failed = failed;
        db_error_none(err);
        ok = update_in_turn(db, u, &w, stmt_off, out, err);
    }
    by_row_end(&w.by);
    return ok;
}

/* w: filled in if rows may have to be changed one by one; nothing was stored
 * if it fails while w->may is set. */
static bool update_found(Db *db, Update *u, uint32_t stmt_off, Output *out, Turns *w, DbError *err) {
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
    const TableKey *own_key = t->norowid ? labels_key(t) : NULL;
    bool key_set = false;
    for (int i = 0; own_key && i < u->n; i++) {
        for (int j = 0; j < own_key->n; j++) key_set |= own_key->cols[j] == target[i];
    }
    const int own_conflict = own_key ? own_key->conflict : t->ipk_conflict;
    const bool keys_move = (rowid_set || key_set) && (u->conflict == OC_NONE ? own_conflict : u->conflict) == OC_REPLACE;
    bool leaves = u->conflict == OC_IGNORE || u->conflict == OC_REPLACE || (u->conflict == OC_NONE && t->conflicts), seen = false;
    for (int i = 0; i < u->n && leaves && !seen; i++) seen = expr_has_subquery(u->exprs[i]);
    w->may = (keys_move || (seen && !u->from)) && !u->at;
    w->reads = seen;
    if (w->may && !u->from) {
        by_row_begin(&w->by);
        for (int i = 0; i < u->n; i++) by_row_reads(db, &w->by, u->exprs[i]);
        w->raw = copy_exprs(a, u->exprs, u->n);
    }
    const bool exprs = !u->from && !u->at; /* (else each row's values are there already) */
    for (int i = 0; i < u->n && exprs; i++) {
        if (!bind_expr(u->exprs[i], &sl, err)) return false;
    }
    const Expr *asked = exprs ? cold_write_asked(db, t, u->where) : NULL;
    if (exprs) u->where = costly_last(&db->stmt_arena, u->where);
    EvalCtx whole;
    eval_ctx_for(&whole, db, &sl, err);
    const Expr *written = u->where;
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
    w->sel = sel;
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
        bool in_order = u->conflict == OC_IGNORE || u->conflict == OC_FAIL;
        /* (which rows a subquery in SET sees changed, and whether two meet in a unique column) */
        for (int i = 0; i < u->n && t->rows.len < LARGE_TABLE_ROWS && !in_order; i++) in_order = expr_has_subquery(u->exprs[i]);
        in_order = in_order || (t->rows.len < LARGE_TABLE_ROWS && sets_unique(db, t, target, u->n));
        if (!match_rows(&ctx, &sl, u->where, in_order, sel, &n, &order, &key, &nkey) || !check_unrun(&ctx, u->where)) return false;
        if (in_order) change_order(&ctx, &sl, exprs ? written : u->where, order, n, &key, &nkey);
    }
    /* SQLite updates in its scan's order in one pass, but collects the
     * rowids first (and then goes in rowid order) when the scan's index
     * holds a changed column, WHERE has a subquery, the rowid changes,
     * OR REPLACE may delete rows or there is a RETURNING */
    bool two_pass = db->ret || rowid_set || key_set || u->conflict == OC_REPLACE || (!u->from && expr_has_subquery(written));
    for (size_t k = 0; t->conflicts && u->conflict == OC_NONE && k < t->keys.len; k++) {
        const TableKey *own = &t->keys.items[k]; /* (UNIQUE … ON CONFLICT REPLACE) */
        for (int i = 0; own->conflict == OC_REPLACE && i < u->n; i++) {
            for (int j = 0; j < own->n; j++) two_pass |= own->cols[j] == target[i];
        }
    }
    const bool *set = nkey && !two_pass ? columns_changed(db, t, &sl, target, u->n, err) : NULL;
    if (nkey && !two_pass && !set) return false;
    for (int k = 0; k < nkey && !two_pass; k++) two_pass = set[key[k]];
    if (two_pass) in_table_order(a, order, n, t->rows.len);
    w->may = w->may && n > 1; /* (one row has no later ones; it may be one in its turn) */
    if (w->may) turns_set(w, t, own_key, order, n, a);
    if (w->may && pre) {
        w->vals = arena_alloc_raw(a, sizeof *w->vals * (n + 1));
        for (size_t j = 0; j < n; j++) w->vals[j] = pre[order[j]] + 1;
    }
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
        w->may = false;
        const bool ok = update_plain(db, u, t, &sl, &ctx, target, order, n, stmt_off, err);
        db->memo = memo;
        db->steady = steady;
        if (!ok) return false;
        flags_unset(sel, order, n);
        flags_give(&db->flags, sel);
        out_changes(out, (long long)n);
        return true;
    }
    /* (a row that stands in shows its generated columns as they will be, too, if somebody looks) */
    Cons shown;
    bool *gens = arena_alloc(a, (size_t)t->ncols + 1), generated = false;
    for (int c = 0; c < t->ncols && progressive; c++) generated |= gens[c] = t->cols[c].gen_sql != NULL;
    generated = generated && set_reads_changes(&ctx, u, t, gens);
    if (generated && !cons_prepare(db, t, &sl, &shown, err)) return false;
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
            for (int g = 0; generated && vals_ok && g < shown.ngens; g++) {
                Value v;
                const int c = shown.gen_order[g];
                vals_ok = cons_generated(&shown, c, nv, rid, &v) && convert_for_column(a, t, c, v, &nv[c], err, stmt_off);
            }
            if (!vals_ok) break;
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
        w->sel = sel = flags_take(&db->flags, t->rows.len + 1);
        for (j = 0; j < n; j++) sel[order[j]] = true;
        v_start = t->version;
    }
    bool *gone = flags_take(&db->flags, t->rows.len + 1);
    w->gone = gone;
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
    /* (subqueries saw all rows changed: those that were left out or deleted, too) */
    bool again = cs.taken, left = cs.ngone != 0;
    for (j = 0; j < n && w->may && !left; j++) left = skip[j];
    if (left && w->may && !again) again = progressive || (u->conflict != OC_IGNORE && set_reads_rows(db, u, t)); /* (a row that is gone counts whatever its columns are) */
    if (again && w->may) {
        flags_unset(gone, order, n);
        unflag(db, sel, order, n, gone, &cs);
        w->sel = w->gone = NULL;
        const bool ok = update_in_turn(db, u, w, stmt_off, out, err);
        w->may = false;
        return ok;
    }
    w->may = false;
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
    for (size_t r = 0; r < t->rows.len && !in_place && notes; r++) { /* (what refers to a deleted row goes before another one gets its key) */
        if (sel[r] ? !fresh[jof[r]] && !stays[jof[r]] : gone[r]) fk_row(db, t, t->rows.items[r], NULL, NULL);
    }
    for (size_t r = 0; r < t->rows.len && !in_place; r++) {
        Row *row = t->rows.items[r];
        if (sel[r]) {
            Row *nr = fresh[jof[r]];
            if (notes && nr) fk_row(db, t, row, nr, changed);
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
