/* The rows of a statement on a table with triggers, one after the other
 * (trigger.h). */
#include "trigger_int.h"

#include <stdlib.h>
#include <string.h>

#include "astwalk.h"
#include "byrow.h"
#include "cold_write.h"
#include "fkey.h"
#include "labels.h"
#include "store.h"

static Table *writable(Db *db, const char *name, DbError *err) {
    Table *t = db_table(db, name);
    if (t) return table_for_write(db, t);
    db_error(err, "no_such_table", ERR_AT_STATEMENT, "no such table: %s", name);
    return NULL;
}

/* The table for the change of one row: in memory, or a stand-in for one in
 * the file (cold_write.h), which is closed before triggers run. Between, t
 * is only looked at for its definition. */
typedef struct Own {
    Table *t, *cold;
} Own;

static bool own_open(Db *db, const char *name, bool whole, Own *o, DbError *err) {
    o->cold = whole ? NULL : cold_write_action(db, name);
    o->t = o->cold ? o->cold : writable(db, name, err);
    return o->t != NULL;
}

/* The change is over (the table may be sorted again). */
static void own_close(Db *db, Own *o, bool ok) {
    if (table_sort_pending()) db_sort_tables(db);
    if (o->cold) cold_write_done(db, o->cold, ok);
    o->cold = NULL;
}

/* A row that a statement has found. In a WITHOUT ROWID table its number is a
 * label, which it may lose while others change (labels.h): its key counts. */
typedef struct At {
    int64_t rowid;
    const Value *key; /* all columns, only those of the PRIMARY KEY are filled in; NULL: by rowid */
} At;

/* That row; NULL: it is not there any more, or *ok = false. */
static Row *own_row(Db *db, Own *o, const At *at, bool *ok, DbError *err) {
    if (o->cold) *ok = cold_write_rowid(db, o->cold, at->rowid, err); /* (labels stay in a table that is not read) */
    if (!*ok) return NULL;
    if (at->key && !o->cold) return labels_row(o->t, at->key);
    Row *row = row_with_rowid(o->t, at->rowid);
    return row && at->key && labels_compare(o->t, labels_key(o->t), row->vals, at->key) ? NULL : row;
}

/* A row that was just stored. */
static Row *stored_row(Db *db, const char *name, int64_t rowid) {
    Table *t = catalog_find(&db->catalog, name);
    return t && (t->part || store_ready(db, t)) ? row_with_rowid(t, rowid) : NULL;
}

/* n rows are to be changed: too many to look each up in the file? */
static void own_many(Db *db, const char *name, size_t n) {
    Table *t = catalog_find(&db->catalog, name);
    if (t && table_cold(t) && !cold_write_few(db, t, n)) store_ready(db, t);
}

/* t's columns, for expressions over a row that is given. */
static void columns_of(Table *t, SourceList *sl, Source *src) {
    *src = (Source){.t = t, .name = t->name};
    *sl = (SourceList){.src = src, .n = 1, .width = t->ncols + 1};
}

/* The row as a BEFORE INSERT trigger sees it: defaults and generated
 * columns are there, a rowid still to be found is -1. check: NOT NULL and
 * CHECK, too. */
static bool new_row(Db *db, const InsertBuf *b, const Value *raw, bool check, TrigRow *nw, DbError *err) {
    Arena *a = &db->stmt_arena;
    const Table *t = b->t;
    InsertBuf one = *b;
    memset(&one.rows, 0, sizeof one.rows);
    Value *full = arena_alloc_raw(a, sizeof(Value) * (size_t)(t->ncols + 1));
    memcpy(full, raw, sizeof(Value) * (size_t)(t->ncols + 1));
    vec_push(&one.rows, full);
    SourceList sl;
    Source src;
    Cons cs;
    columns_of(b->t, &sl, &src);
    const bool ok = cons_prepare(db, b->t, &sl, &cs, err) && insert_fill(&one, &cs, err);
    vec_free(&one.rows);
    int64_t rowid = -1;
    const bool known = ok && insert_rowid(b, raw, full, &rowid);
    if (t->ipk >= 0 && !known) {
        full[t->ipk] = v_int(-1);
        if (ok && cs.late && !cons_late(&cs, full, -1, b->off, err)) return false;
    }
    *nw = trig_row(db, t, full, v_int(rowid));
    if (!ok || !check || cons_row_checks(&cs, full, rowid, b->ins->conflict, b->off, err)) return ok;
    db->failed = cs.failed;
    return false;
}

static Expr *rowid_of(Arena *a, const char *table, uint32_t off) {
    Expr *e = arena_alloc(a, sizeof *e);
    *e = (Expr){.kind = EX_COLUMN, .name = OWN_ROWID, .table = table, .off = off};
    return e;
}

static Expr *is_rowid(Arena *a, int64_t rowid, uint32_t off) {
    Expr *key = arena_alloc(a, sizeof *key), *eq = arena_alloc(a, sizeof *eq);
    *key = (Expr){.kind = EX_LITERAL, .lit = v_int(rowid), .off = off};
    *eq = (Expr){.kind = EX_BINARY, .op = OP_EQ, .a = rowid_of(a, NULL, off), .b = key, .off = off};
    return eq;
}

/* The new row b has gets the rowid it would get now (rows go first, and
 * then another would be free). */
static void fix_rowid(InsertBuf *b) {
    Table *t = b->t;
    const int64_t rowid = table_top_rowid(t) + 1;
    b->rows.items[0][t->ipk >= 0 ? t->ipk : t->ncols] = v_int(rowid);
    if (t->ipk >= 0) return;
    int *target = arena_alloc(b->a, sizeof *target * (size_t)(b->ntarget + 1));
    memcpy(target, b->target, sizeof *target * (size_t)b->ntarget);
    target[b->ntarget] = t->ncols;
    bool *again = arena_alloc(b->a, (size_t)b->ntarget + 1);
    if (b->again) memcpy(again, b->again, (size_t)b->ntarget);
    b->target = target, b->again = again;
    b->ntarget++;
}

/* OR REPLACE where foreign keys mean the table: the rows in the way of b's
 * one go first, each followed by what ON DELETE does, in SQLite's order: by
 * the rowid, then by the keys, the newest first. A row that is in the way
 * after that (an action's trigger stored it) is an error. */
static bool make_way(Db *db, InsertBuf *b, Insert *ins, const char *name, DbError *err) {
    struct RetRows *ret = db->ret;
    int64_t rowid = 0;
    const bool known = insert_rowid(b, b->rows.items[0], b->rows.items[0], &rowid);
    bool ok = true, first = true, others = false;
    const Table *def = b->t;
    for (size_t x = 0; x < def->xindexes.len; x++) others |= def->xindexes.items[x].unique; /* (left to insert_store) */
    db->ret = NULL;
    for (size_t k = def->keys.len + 1; ok && k-- > 0;) { /* (the last: the rowid) */
        TrigRow nw = {0};
        Own o = {0};
        ok = new_row(db, b, b->rows.items[0], first, &nw, err) && own_open(db, name, false, &o, err);
        if (!ok) break;
        b->t = o.t;
        if (o.cold) { /* the rows in its way */
            Value *row = (Value *)nw.vals; /* (new_row's own) */
            if (!known && o.t->ipk >= 0) row[o.t->ipk] = v_null();
            ok = cold_insert_rows(db, o.t, &row, 1, o.t->ipk >= 0 ? o.t->ipk : known ? o.t->ncols : -1, false, err);
        }
        const Row *hit = !ok ? NULL : k < b->t->keys.len ? row_with_key(b->t, &b->t->keys.items[k], nw.vals, false)
                         : known ? row_with_rowid(b->t, rowid) : NULL;
        if (!hit) {
            own_close(db, &o, ok);
            continue;
        }
        for (int c = 0; first && c < b->t->ncols; c++) { /* (REPLACE stores the DEFAULT for a NULL that may not be) */
            if (b->t->cols[c].not_null && c != b->t->ipk && b->rows.items[0][c].type == VT_NULL) b->rows.items[0][c] = nw.vals[c];
        }
        if (first && !known && b->t->last_rowid < INT64_MAX) fix_rowid(b);
        first = false;
        Delete one = {.table = name, .table_off = b->off, .where = is_rowid(b->a, hit->rowid, b->off)};
        Output count;
        out_init(&count, NULL, true);
        ok = delete_rows(db, &one, &count, err);
        out_free(&count);
        own_close(db, &o, ok);
        ok = ok && fk_actions(db, false, err);
    }
    b->t = catalog_find(&db->catalog, name);
    if (!first && !others) ins->conflict = OC_ABORT;
    db->ret = ret;
    return ok;
}

bool trig_insert(Db *db, InsertBuf *b, const TrigSet *s, Output *out, DbError *err) {
    const Insert *ins = b->ins;
    const char *name = arena_strndup(b->a, b->t->name, strlen(b->t->name));
    /* (values may lie in rows that a trigger deletes) */
    for (size_t r = 0; r < b->rows.len; r++) {
        for (int c = 0; c <= b->t->ncols; c++) b->rows.items[r][c] = value_copy(b->a, b->rows.items[r][c]);
    }
    long long changes = 0;
    bool ok = true;
    /* (each row binds ON CONFLICT's clauses to the table as it is then) */
    Insert plain = *ins;
    plain.rows = NULL, plain.lits = NULL, plain.select = NULL;
    const Insert *head = ast_copy_insert(b->a, &plain);
    ByRow *by = b->by;
    for (int k = 0; by && k < head->nups; k++) {
        for (int i = 0; i < head->ups[k].n; i++) by_row_reads(db, by, head->ups[k].exprs[i]);
        by_row_reads(db, by, head->ups[k].where);
    }
    const bool replaces = ins->conflict == OC_REPLACE || (ins->conflict == OC_NONE && b->t->conflicts);
    const bool whole = ins->nups && !upsert_stays_cold(db, b->t, ins);
    trig_start(db);
    if (!whole) own_many(db, name, b->rows.len);
    for (size_t r = 0; r < b->rows.len && ok; r++) {
        Nest n;
        nest_begin(db, &n, true);
        Arena *a = &db->stmt_arena;
        InsertBuf one = *b;
        one.a = a;
        Insert *own = ast_copy_insert(a, head);
        if (by) by_row_sees(db, by);
        one.ins = own;
        one.t = whole ? writable(db, name, err) : catalog_find(&db->catalog, name);
        ok = one.t != NULL;
        memset(&one.rows, 0, sizeof one.rows);
        memset(&one.given, 0, sizeof one.given);
        bool skip = false;
        if (ok) {
            const size_t w = sizeof(Value) * (size_t)(one.t->ncols + 1);
            vec_push(&one.rows, memcpy(arena_alloc_raw(a, w), b->rows.items[r], w));
            if (b->given.len) vec_push(&one.given, b->given.items[r]);
        }
        if (ok && s->n[TR_BEFORE]) {
            TrigRow nw;
            ok = new_row(db, &one, one.rows.items[0], false, &nw, err) && trig_fire(db, s, TR_BEFORE, &nw, NULL, ins->conflict, &skip, err);
            if (ok && !skip) ok = (one.t = whole ? writable(db, name, err) : catalog_find(&db->catalog, name)) != NULL; /* (perhaps another one now) */
        }
        if (ok && !skip && replaces && fk_noting(db)) ok = make_way(db, &one, own, name, err);
        Own o = {one.t, NULL};
        if (ok && !skip && !ins->nups) ok = own_open(db, name, false, &o, err); /* (insert_upsert has its own) */
        if (ok && !skip) {
            Output count;
            out_init(&count, NULL, true);
            one.t = o.t;
            one.stored = 0;
            ok = ins->nups ? insert_upsert(db, &one, &count, err) : insert_store(db, &one, &count, err);
            changes += count.changes;
            const bool stored = ins->nups ? one.stored > 0 : count.changes > 0;
            const int64_t at = db->stored_rowid;
            out_free(&count);
            own_close(db, &o, ok);
            ok = ok && fk_actions(db, false, err);
            Row *row = ok && stored && s->n[TR_AFTER] ? stored_row(db, name, at) : NULL;
            if (row) {
                row_ref(row);
                const Table *t = catalog_find(&db->catalog, name);
                const TrigRow nw = trig_row(db, t, row->vals, v_int(row->rowid));
                ok = trig_fire(db, s, TR_AFTER, &nw, NULL, ins->conflict, &skip, err);
                row_unref(row);
            }
        }
        vec_free(&one.rows);
        vec_free(&one.given);
        nest_end(db, &n);
    }
    return trig_finish(db, ok, changes, out, err);
}

typedef struct Found {
    VEC(At) rows;
    Arena *a;          /* keys go there */
    const TableKey *k; /* WITHOUT ROWID: the PRIMARY KEY, */
    int ncols;         /* … and the table's columns */
} Found;

/* The key in vals, a row of the PRIMARY KEY's columns. */
static const Value *key_of(Arena *a, const TableKey *k, int ncols, const Value *vals) {
    Value *key = arena_alloc(a, sizeof *key * (size_t)(ncols + 1));
    for (int j = 0; j < k->n; j++) key[k->cols[j]] = value_copy(a, vals[j]);
    return key;
}

/* cols[at …] for the PRIMARY KEY of the table called name, if it is WITHOUT
 * ROWID; how many columns. */
static int key_columns(Db *db, const char *name, const char *alias, uint32_t off, ResultCol *cols) {
    const Table *t = catalog_find(&db->catalog, name);
    const TableKey *k = t && t->norowid ? labels_key(t) : NULL;
    for (int j = 0; k && j < k->n; j++) {
        Expr *e = arena_alloc(&db->stmt_arena, sizeof *e);
        const char *c = t->cols[k->cols[j]].name;
        *e = (Expr){.kind = EX_COLUMN, .name = arena_strndup(&db->stmt_arena, c, strlen(c)), .table = alias, .off = off};
        cols[j] = (ResultCol){e, NULL, "key"};
    }
    return k ? k->n : 0;
}

static bool found_begin(RowSink *k, int ncols, const char *const *names) {
    (void)k, (void)ncols, (void)names;
    return true;
}

static bool found_row(RowSink *k, const Value *vals) {
    Found *f = k->ud;
    if (vals[0].type == VT_INT) vec_push(&f->rows, ((At){vals[0].u.i, f->k ? key_of(f->a, f->k, f->ncols, vals + 1) : NULL}));
    return true;
}

static int by_id(const void *a, const void *b) {
    const int64_t x = ((const At *)a)->rowid, y = ((const At *)b)->rowid;
    return (x > y) - (x < y);
}

/* The rowids of the rows WHERE keeps, ascending (as SQLite goes through
 * them when a table has triggers). */
static bool find_rows(Db *db, const char *table, const char *alias, char schema, uint32_t off, const Expr *where, const ByRow *by, Found *f, DbError *err) {
    Nest n;
    nest_begin(db, &n, false);
    by_row_sees(db, by);
    Arena *a = &db->stmt_arena;
    const Table *t = catalog_find(&db->catalog, table);
    f->a = &n.arena; /* (the outer statement's) */
    f->k = t && t->norowid ? labels_key(t) : NULL;
    f->ncols = t ? t->ncols : 0;
    ResultCol *cols = arena_alloc(a, sizeof *cols * (size_t)(f->ncols + 2));
    cols[0] = (ResultCol){rowid_of(a, NULL, off), NULL, "rowid"};
    const int ncols = 1 + key_columns(db, table, NULL, off, cols + 1);
    FromItem from = {.name = table, .alias = alias, .off = off, .schema = schema, .real = true};
    Select q = {.off = off, .cols = cols, .ncols = ncols, .from = &from, .nfrom = 1, .where = ast_copy_expr(a, where, NULL, NULL)};
    RowSink sink = {.begin = found_begin, .row = found_row, .ud = f, .err = err};
    const bool ok = run_select(db, &q, &sink, err, NULL);
    nest_end(db, &n);
    if (f->rows.len > 1) qsort(f->rows.items, f->rows.len, sizeof *f->rows.items, by_id);
    return ok;
}

/* The column of t that cols[i] names; ncols: the rowid; -1: none. */
static int target_of(const Table *t, const char *name) {
    const int c = table_find_column(t, name);
    return c >= 0 ? c : !names_rowid(t, name) ? -1 : t->ipk >= 0 ? t->ipk : t->ncols;
}

/* NEW of an UPDATE: the row with SET's values, generated columns after them. */
static bool updated_row(Db *db, Table *t, const Update *u, const Row *row, TrigRow *nw, DbError *err) {
    Arena *a = &db->stmt_arena;
    Value *v = arena_alloc_raw(a, sizeof(Value) * (size_t)(t->ncols + 1));
    memcpy(v, row->vals, sizeof(Value) * (size_t)t->ncols);
    v[t->ncols] = v_int(row->rowid);
    for (int i = 0; i < u->n; i++) {
        const int c = target_of(t, u->cols[i]);
        if (c < 0) continue; /* (the UPDATE says so) */
        if (c == t->ncols) v[c] = apply_affinity(a, u->exprs[i]->lit, AFF_INTEGER);
        else if (!convert_for_column(a, t, c, u->exprs[i]->lit, &v[c], err, ERR_AT_STATEMENT)) return false;
    }
    Value rowid = t->ipk >= 0 ? v[t->ipk] : v[t->ncols];
    bool gen = false;
    for (int c = 0; c < t->ncols; c++) gen |= t->cols[c].gen_sql != NULL;
    if (gen) {
        SourceList sl;
        Source src;
        Cons cs;
        columns_of(t, &sl, &src);
        if (!cons_prepare(db, t, &sl, &cs, err)) return false;
        for (int g = 0; g < cs.ngens; g++) {
            const int c = cs.gen_order[g];
            Value x;
            if (!cons_generated(&cs, c, v, rowid.type == VT_INT ? rowid.u.i : 0, &x) || !convert_for_column(a, t, c, x, &v[c], err, ERR_AT_STATEMENT)) return false;
        }
    }
    *nw = trig_row(db, t, v, rowid);
    return true;
}

/* SET's values for one row as literals: what is left is UPDATE t SET cols =
 * literals WHERE rowid = the row's. */
static bool set_values(Db *db, Table *t, const Update *u, const Row *row, Update *one, DbError *err) {
    Arena *a = &db->stmt_arena;
    Update *c = ast_copy_update(a, u);
    SourceList sl;
    Source src;
    columns_of(t, &sl, &src);
    if (u->alias) src.name = u->alias;
    EvalCtx ctx;
    eval_ctx_for(&ctx, db, &sl, err);
    ctx.row = row->vals;
    ctx.rowid = row->rowid;
    for (int i = 0; i < u->n; i++) {
        Value v;
        if (!bind_expr(c->exprs[i], &sl, err) || !eval_expr(&ctx, c->exprs[i], &v)) return false;
        Expr *lit = arena_alloc(a, sizeof *lit);
        *lit = (Expr){.kind = EX_LITERAL, .lit = value_copy(a, v), .off = u->exprs[i]->off};
        c->exprs[i] = lit;
    }
    c->where = is_rowid(a, row->rowid, u->table_off);
    c->from = NULL;
    *one = *c;
    return true;
}

/* UPDATE of one row: BEFORE triggers, the change, AFTER triggers. */
static bool update_one(Db *db, const Update *u, const char *name, const TrigSet *s, bool whole, const At *at, uint32_t off, long long *changes, DbError *err) {
    Own o;
    bool ok = true, skip = false;
    if (!own_open(db, name, whole, &o, err)) return false;
    const bool cold = o.cold != NULL;
    Row *old = own_row(db, &o, at, &ok, err);
    if (old) row_ref(old);
    own_close(db, &o, ok);
    if (!old) return ok; /* (a trigger deleted it) */
    Table *t = o.t;
    const int64_t rowid = old->rowid;
    const TrigRow was = trig_row(db, t, old->vals, v_int(rowid));
    Update one;
    ok = set_values(db, t, u, old, &one, err);
    if (ok && s->n[TR_BEFORE]) {
        TrigRow nw;
        ok = updated_row(db, t, &one, old, &nw, err) && trig_fire(db, s, TR_BEFORE, &nw, &was, u->conflict, &skip, err);
    }
    if (ok && !skip && (cold || s->n[TR_BEFORE])) {
        ok = own_open(db, name, whole, &o, err);
        const Row *row = ok ? own_row(db, &o, at, &ok, err) : NULL;
        if (ok && !row) skip = true;
        if (row && row->rowid != rowid) one.where = is_rowid(&db->stmt_arena, row->rowid, u->table_off); /* (another label) */
        if (!ok || skip) own_close(db, &o, ok);
    }
    if (ok && !skip) {
        Output count;
        out_init(&count, NULL, true);
        ok = update_rows(db, &one, off, &count, err);
        *changes += count.changes;
        const bool done = ok && count.changes > 0;
        const int64_t now = done ? db->stored_rowid : rowid; /* its rowid after the change */
        out_free(&count);
        own_close(db, &o, ok);
        ok = ok && fk_actions(db, false, err);
        Row *row = ok && done && s->n[TR_AFTER] ? stored_row(db, name, now) : NULL;
        t = catalog_find(&db->catalog, name);
        if (row) {
            row_ref(row);
            const TrigRow nw = trig_row(db, t, row->vals, v_int(now));
            ok = trig_fire(db, s, TR_AFTER, &nw, &was, u->conflict, &skip, err);
            row_unref(row);
        }
    }
    row_unref(old);
    return ok;
}

/* UPDATE … FROM: per row (the last of each rowid) SET's values as the join
 * gives them. */
typedef struct FromRows {
    Arena *a;
    int n;
    VEC(Value *) rows; /* rowid, values */
} FromRows;

static bool from_row(RowSink *k, const Value *vals) {
    FromRows *f = k->ud;
    if (vals[0].type != VT_INT) return true;
    Value *v = arena_alloc_raw(f->a, sizeof(Value) * (size_t)(f->n + 1));
    for (int i = 0; i <= f->n; i++) v[i] = value_copy(f->a, vals[i]);
    vec_push(&f->rows, v);
    return true;
}

static int by_first(const void *x, const void *y, void *ud) {
    (void)ud;
    const int64_t a = (*(Value *const *)x)[0].u.i, b = (*(Value *const *)y)[0].u.i;
    return (a > b) - (a < b);
}

static bool from_rows(Db *db, const Update *u, FromRows *f, DbError *err) {
    Arena *a = &db->stmt_arena;
    Update *c = ast_copy_update(a, u);
    Select *q = c->from;
    FromItem *from = arena_alloc(a, sizeof *from * (size_t)(q->nfrom + 2));
    from[0] = (FromItem){.name = u->table, .alias = u->alias, .off = u->table_off, .schema = u->schema, .real = true};
    memcpy(from + 1, q->from, sizeof *from * (size_t)q->nfrom);
    if (q->nfrom && !from[1].on && from[1].join == JOIN_INNER && !from[1].natural) from[1].join = JOIN_CROSS, from[1].comma = true;
    q->from = from;
    q->nfrom++;
    const Table *t = catalog_find(&db->catalog, u->table);
    q->cols = arena_alloc(a, sizeof *q->cols * (size_t)(u->n + (t ? t->ncols : 0) + 2));
    q->cols[0] = (ResultCol){rowid_of(a, u->alias ? u->alias : u->table, u->table_off), NULL, "rowid"};
    for (int i = 0; i < u->n; i++) q->cols[1 + i] = (ResultCol){c->exprs[i], NULL, u->cols[i]};
    q->ncols = 1 + u->n + key_columns(db, u->table, u->alias ? u->alias : u->table, u->table_off, q->cols + 1 + u->n);
    q->where = c->where;
    *f = (FromRows){.a = a, .n = q->ncols - 1};
    RowSink sink = {.begin = found_begin, .row = from_row, .ud = f, .err = err};
    return run_select(db, q, &sink, err, NULL);
}

static bool update_from(Db *db, Update *u, const char *name, const TrigSet *s, bool whole, uint32_t off, long long *changes, DbError *err) {
    FromRows f;
    bool ok = from_rows(db, u, &f, err);
    /* (stable: the last row of a rowid stays the last) */
    if (f.rows.len > 1) sort_with(f.rows.items, f.rows.len, sizeof *f.rows.items, by_first, NULL);
    Update one = *u;
    one.from = NULL;
    one.where = NULL;
    one.exprs = arena_alloc(&db->stmt_arena, sizeof *one.exprs * (size_t)(u->n + 1));
    if (!whole) own_many(db, name, f.rows.len);
    for (size_t r = 0; r < f.rows.len && ok; r++) {
        const Value *v = f.rows.items[r];
        if (r + 1 < f.rows.len && f.rows.items[r + 1][0].u.i == v[0].u.i) continue;
        Nest n;
        nest_begin(db, &n, true);
        for (int i = 0; i < u->n; i++) {
            one.exprs[i] = arena_alloc(&db->stmt_arena, sizeof(Expr));
            *one.exprs[i] = (Expr){.kind = EX_LITERAL, .lit = v[1 + i], .off = u->exprs[i]->off};
        }
        const Table *t = catalog_find(&db->catalog, name);
        const At at = {v[0].u.i, f.n > u->n ? key_of(&db->stmt_arena, labels_key(t), t->ncols, v + 1 + u->n) : NULL};
        ok = update_one(db, &one, name, s, whole, &at, off, changes, err);
        nest_end(db, &n);
    }
    vec_free(&f.rows);
    return ok;
}

bool trig_update(Db *db, Update *u, const TrigSet *s, uint32_t off, Output *out, DbError *err) {
    long long changes = 0;
    const char *name = u->table;
    const Table *t = catalog_find(&db->catalog, name);
    const bool whole = u->conflict == OC_REPLACE || (t && cold_write_moves(t, u));
    trig_start(db);
    if (u->from) {
        const bool done = update_from(db, u, name, s, whole, off, &changes, err);
        return trig_finish(db, done, changes, out, err);
    }
    Found f = {0};
    ByRow by;
    by_row_begin(&by);
    bool in_set = false, reads = expr_has_subquery(u->where);
    for (int i = 0; i < u->n; i++) in_set |= expr_has_subquery(u->exprs[i]);
    reads |= in_set;
    if (reads) by_row_with(db, &by);
    bool ok = find_rows(db, name, u->alias, u->schema, u->table_off, u->where, &by, &f, err);
    if (ok && !f.rows.len) { /* (changes nothing, but looks at the names) */
        Own o;
        ok = own_open(db, name, whole || reads, &o, err);
        if (ok) ok = update_rows(db, u, off, out, err), own_close(db, &o, ok);
    }
    if (!whole) own_many(db, name, f.rows.len);
    const Update *each = u;
    if (in_set && ok) {
        Update *c = ast_copy_update(&db->stmt_arena, u);
        for (int i = 0; i < c->n; i++) by_row_reads(db, &by, c->exprs[i]);
        each = c;
    }
    for (size_t i = 0; i < f.rows.len && ok; i++) {
        Nest n;
        nest_begin(db, &n, true);
        if (in_set) by_row_sees(db, &by);
        ok = update_one(db, each, name, s, whole, &f.rows.items[i], off, &changes, err);
        nest_end(db, &n);
    }
    by_row_end(&by);
    vec_free(&f.rows);
    return trig_finish(db, ok, changes, out, err);
}

bool trig_delete(Db *db, Delete *d, const TrigSet *s, Output *out, DbError *err) {
    long long changes = 0;
    const char *name = d->table;
    Found f = {0};
    trig_start(db);
    ByRow by;
    by_row_begin(&by);
    if (expr_has_subquery(d->where)) by_row_with(db, &by);
    bool ok = find_rows(db, name, d->alias, d->schema, d->table_off, d->where, &by, &f, err);
    by_row_end(&by);
    own_many(db, name, f.rows.len);
    for (size_t i = 0; i < f.rows.len && ok; i++) {
        Nest n;
        nest_begin(db, &n, true);
        Own o;
        ok = own_open(db, name, false, &o, err);
        Row *row = ok ? own_row(db, &o, &f.rows.items[i], &ok, err) : NULL;
        if (row) row_ref(row);
        const Table *t = o.t;
        own_close(db, &o, ok);
        if (row) {
            const TrigRow was = trig_row(db, t, row->vals, v_int(row->rowid));
            bool skip = false;
            ok = trig_fire(db, s, TR_BEFORE, NULL, &was, OC_NONE, &skip, err);
            if (ok && !skip) ok = own_open(db, name, false, &o, err);
            if (ok && !skip) {
                const Row *now = s->n[TR_BEFORE] ? own_row(db, &o, &f.rows.items[i], &ok, err) : row; /* (it may have another label) */
                Delete one = *d;
                one.where = is_rowid(&db->stmt_arena, now ? now->rowid : row->rowid, d->table_off);
                Output count;
                out_init(&count, NULL, true);
                ok = ok && (!now || delete_rows(db, &one, &count, err));
                changes += count.changes;
                const bool done = ok && count.changes > 0;
                out_free(&count);
                own_close(db, &o, ok);
                ok = ok && fk_actions(db, false, err);
                if (ok && done) ok = trig_fire(db, s, TR_AFTER, NULL, &was, OC_NONE, &skip, err);
            }
            row_unref(row);
        }
        nest_end(db, &n);
    }
    vec_free(&f.rows);
    return trig_finish(db, ok, changes, out, err);
}
