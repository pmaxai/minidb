/* PRAGMA index_list(t), index_info(i), index_xinfo(i), table_list and
 * database_list as SQLite, also as the table functions
 * pragma_index_list(…) etc. (pragma.h). The indexes
 * of a table: named unique keys and plain indexes (catalog TableKeys),
 * indexes on expressions / partial ones (XIndex), and the unnamed
 * PRIMARY KEY / UNIQUE constraint keys under SQLite's names
 * sqlite_autoindex_<table>_<n>. Vector indexes are minidb's own: not listed. */
#include "exec_int.h"
#include "fkey.h"
#include "func_conn.h"
#include "functions.h"
#include "pragma.h"
#include "xindex.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct IdxRef {
    Table *t;
    const TableKey *k; /* or */
    const XIndex *x;
    const char *name;  /* (statement arena for autoindexes) */
    bool unique, partial;
    const char *origin; /* "c" CREATE INDEX, "u" UNIQUE, "pk" PRIMARY KEY */
    uint64_t seq;
} IdxRef;

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

/* t's indexes (malloc'd, *n of them) in creation order. */
static IdxRef *table_refs(Db *db, Table *t, size_t *n) {
    IdxRef *r = xmalloc(sizeof *r * (t->keys.len + t->indexes.len + t->xindexes.len + 1));
    size_t m = 0;
    int auto_n = 0;
    for (size_t i = 0; i < t->keys.len; i++) {
        const TableKey *k = &t->keys.items[i];
        const char *name = k->name;
        if (!name) {
            char buf[512];
            snprintf(buf, sizeof buf, "sqlite_autoindex_%s_%d", t->name, ++auto_n);
            name = arena_strndup(&db->stmt_arena, buf, strlen(buf));
        }
        r[m++] = (IdxRef){t, k, NULL, name, true, false, k->name ? "c" : k->primary ? "pk" : "u", k->seq};
    }
    for (size_t i = 0; i < t->indexes.len; i++) {
        const TableKey *k = &t->indexes.items[i];
        r[m++] = (IdxRef){t, k, NULL, k->name, false, false, "c", k->seq};
    }
    for (size_t i = 0; i < t->xindexes.len; i++) {
        const XIndex *x = &t->xindexes.items[i];
        r[m++] = (IdxRef){t, NULL, x, x->name, x->unique, x->partial, "c", x->seq};
    }
    for (size_t i = 1; i < m; i++) { /* (insertion sort by seq: few indexes) */
        IdxRef v = r[i];
        size_t j = i;
        for (; j > 0 && r[j - 1].seq > v.seq; j--) r[j] = r[j - 1];
        r[j] = v;
    }
    *n = m;
    return r;
}

static Value text(const char *s) { return s ? v_text(s, (uint32_t)strlen(s)) : v_null(); }

/* index_list: newest first, but those with ON CONFLICT REPLACE at the end,
 * as SQLite's list of a table's indexes. */
static bool index_list_rows(Db *db, const char *name, void (*emit)(void *, const Value *), void *ud) {
    Table *t = name ? catalog_find(&db->catalog, name) : NULL;
    if (!t || t->view_sql) return true;
    size_t n;
    IdxRef *r = table_refs(db, t, &n);
    int64_t seq = 0;
    for (size_t i = 0; i < 2 * n; i++) {
        const IdxRef *x = &r[n - 1 - i % n];
        if ((x->k && x->k->conflict == OC_REPLACE) != (i >= n)) continue;
        Value row[5] = {v_int(seq++), text(x->name), v_int(x->unique), text(x->origin), v_int(x->partial)};
        emit(ud, row);
    }
    free(r);
    return true;
}

static bool find_ref(Db *db, const char *name, IdxRef *out) {
    *out = (IdxRef){0};
    size_t it = 0;
    const HmEntry *e;
    bool found = false;
    while (!found && hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        size_t n;
        IdxRef *r = table_refs(db, t, &n);
        for (size_t i = 0; i < n && !found; i++) {
            if (same(r[i].name, name)) {
                *out = r[i];
                found = true;
            }
        }
        free(r);
    }
    return found;
}

typedef struct XCol {
    int cid, coll; /* cid -1: the rowid, -2: an expression */
    bool desc, key;
} XCol;

/* What an index of a WITHOUT ROWID table holds behind its own columns, in
 * place of the rowid: the PRIMARY KEY's that are not among them, the index of
 * the PRIMARY KEY itself all others of the table. Into c from n on; how many
 * there are then. (made: by CREATE INDEX; SQLite does not note DESC in others.) */
static int behind_key(const Table *t, bool primary, bool made, XCol *c, int n) {
    const TableKey *pk = NULL;
    for (size_t i = 0; i < t->keys.len; i++) {
        if (t->keys.items[i].primary) pk = &t->keys.items[i];
    }
    if (!pk) return n;
    for (int j = 0; j < (primary ? t->ncols : pk->n); j++) {
        const XCol x = {primary ? j : pk->cols[j], primary ? 0 : key_coll(t, pk, j), !primary && made && pk->desc && pk->desc[j], false};
        bool there = primary && t->cols[j].gen_sql && !t->cols[j].gen_stored;
        for (int i = 0; i < n && !there; i++) there = c[i].cid == x.cid && (primary || c[i].coll == x.coll);
        if (!there) c[n++] = x;
    }
    return n;
}

/* index_info (seqno, cid, name) / index_xinfo (… desc, coll, key, then
 * the rowid as a last, non-key column). */
static bool index_info_rows(Db *db, const char *name, bool x, void (*emit)(void *, const Value *), void *ud,
                            DbError *err) {
    IdxRef r;
    if (!name || !find_ref(db, name, &r)) return true;
    const Table *t = r.t;
    int n, *cids, *colls;
    bool *desc = NULL;
    if (r.k) {
        n = r.k->n;
        cids = arena_alloc(&db->stmt_arena, sizeof(int) * (size_t)(n + 1));
        colls = arena_alloc(&db->stmt_arena, sizeof(int) * (size_t)(n + 1));
        for (int j = 0; j < n; j++) {
            cids[j] = r.k->cols[j];
            colls[j] = key_coll(t, r.k, j);
        }
        desc = r.k->desc;
    } else if (!xindex_items(db, r.t, r.x, &n, &cids, &colls, &desc, err)) {
        return false;
    }
    XCol *c = arena_alloc(&db->stmt_arena, sizeof *c * (size_t)(n + t->ncols + 1));
    for (int j = 0; j < n; j++) c[j] = (XCol){cids[j], colls[j], desc && desc[j], true};
    if (x && t->norowid) n = behind_key(t, r.k && r.k->primary, !r.k || r.k->name, c, n);
    else if (x) c[n++] = (XCol){-1, 0, false, false};
    for (int j = 0; j < n; j++) {
        const Value row[6] = {v_int(j), v_int(c[j].cid), c[j].cid >= 0 ? text(t->cols[c[j].cid].name) : v_null(),
                              v_int(c[j].desc), text(collation_name(c[j].coll)), v_int(c[j].key)};
        emit(ud, row);
    }
    return true;
}

static void count_row(void *ud, const Value *row) {
    (void)row;
    ++*(int *)ud;
}

static int by_seq(const void *a, const void *b) {
    const Table *x = *(Table *const *)a, *y = *(Table *const *)b;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

/* The tables and views (only the one of that name), in creation order, then
 * those of the schemas. */
static bool table_list_rows(Db *db, const char *only, void (*emit)(void *, const Value *), void *ud, DbError *err) {
    VEC(Table *) v = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        if (!is_hidden_name(((const Table *)e->value)->name)) vec_push(&v, (Table *)e->value);
    }
    if (v.len) qsort(v.items, v.len, sizeof *v.items, by_seq);
    bool ok = true;
    for (size_t i = 0; ok && i < 2 * v.len; i++) { /* (first main's, then the session's own) */
        const Table *t = v.items[i % v.len];
        if (t->temp != (i >= v.len) || (only && !same(only, t->name))) continue;
        int n = t->fts ? 2 : 0; /* (its hidden columns: its own name and rank) */
        ok = pragma_table_info_rows(db, t->name, true, count_row, &n, err);
        if (!ok && t->view_sql) { /* (what it reads is gone) */
            memset(err, 0, sizeof *err);
            ok = true;
        }
        const Value row[6] = {text(t->temp ? "temp" : "main"), text(t->name), text(t->fts ? "virtual" : t->view_sql ? "view" : "table"),
                              v_int(n), v_int(t->norowid), v_int(t->strict)};
        if (ok) emit(ud, row);
    }
    vec_free(&v);
    const char *const own[2] = {"sqlite_schema", "sqlite_temp_schema"};
    for (int k = 0; k < 2 && ok; k++) {
        const Value row[6] = {text(k ? "temp" : "main"), text(own[k]), text("table"), v_int(5), v_int(0), v_int(0)};
        if (!only || same(only, own[k])) emit(ud, row);
    }
    return ok;
}

/* A row per function and number of arguments (-1: any). */
static void function_list_rows(void (*emit)(void *, const Value *), void *ud) {
    enum { DETERMINISTIC = 0x800, INNOCUOUS = 0x200000 }; /* (SQLite's flags) */
    const FuncDef *f;
    bool scalar;
    for (size_t i = 0; (f = function_at(i, &scalar)); i++) {
        const int last = f->max_args < 0 ? -1 : f->max_args;
        for (int n = last < 0 ? -1 : f->min_args; n <= last; n++) {
            emit(ud, (const Value[6]){text(f->name), v_int(1), text(scalar ? "s" : "w"), text("utf8"), v_int(n), v_int(INNOCUOUS | (scalar && !f->nondet ? DETERMINISTIC : 0))});
        }
    }
}

enum { PL_TABLE_INFO, PL_INDEX_LIST, PL_INDEX_INFO, PL_INDEX_XINFO, PL_TABLE_XINFO, PL_TABLE_LIST, PL_DATABASE_LIST, PL_FOREIGN_KEY_LIST, PL_FOREIGN_KEY_CHECK, PL_FUNCTION_LIST, PL_COLLATION_LIST, PL_COMPILE_OPTIONS, PL_N };
static const char *const pl_names[PL_N] = {"table_info", "index_list", "index_info", "index_xinfo", "table_xinfo", "table_list", "database_list",
                                           "foreign_key_list", "foreign_key_check", "function_list", "collation_list", "compile_options"};
static const char *const cols_table_list[] = {"schema", "name", "type", "ncol", "wr", "strict"};
static const char *const cols_database_list[] = {"seq", "name", "file"};
static const char *const cols_table_info[] = {"cid", "name", "type", "notnull", "dflt_value", "pk", "hidden"};
static const char *const cols_index_list[] = {"seq", "name", "unique", "origin", "partial"};
static const char *const cols_foreign_key_list[] = {"id", "seq", "table", "from", "to", "on_update", "on_delete", "match"};
static const char *const cols_foreign_key_check[] = {"table", "rowid", "parent", "fkid"};
static const char *const cols_function_list[] = {"name", "builtin", "type", "enc", "narg", "flags"};
static const char *const cols_collation_list[] = {"seq", "name"};
static const char *const cols_compile_options[] = {"compile_options"};
static const char *const cols_index_info[] = {"seqno", "cid", "name", "desc", "coll", "key"};

int pragma_list_kind(const char *name, size_t n) {
    for (int k = 0; k < PL_N; k++) {
        if (n == strlen(pl_names[k]) && ascii_casecmp_n(name, n, pl_names[k], n) == 0) return k;
    }
    return -1;
}

bool pragma_list_alone(int kind) { return kind == PL_TABLE_LIST || kind == PL_DATABASE_LIST || kind >= PL_FOREIGN_KEY_CHECK; }

const char *const *pragma_list_cols(int kind, int *ncols) {
    switch (kind) {
    case PL_TABLE_LIST: *ncols = 6; return cols_table_list;
    case PL_DATABASE_LIST: *ncols = 3; return cols_database_list;
    case PL_FOREIGN_KEY_LIST: *ncols = 8; return cols_foreign_key_list;
    case PL_FOREIGN_KEY_CHECK: *ncols = 4; return cols_foreign_key_check;
    case PL_FUNCTION_LIST: *ncols = 6; return cols_function_list;
    case PL_COLLATION_LIST: *ncols = 2; return cols_collation_list;
    case PL_COMPILE_OPTIONS: *ncols = 1; return cols_compile_options;
    case PL_TABLE_INFO: *ncols = 6; return cols_table_info;
    case PL_TABLE_XINFO: *ncols = 7; return cols_table_info;
    case PL_INDEX_LIST: *ncols = 5; return cols_index_list;
    case PL_INDEX_INFO: *ncols = 3; return cols_index_info;
    default: *ncols = 6; return cols_index_info;
    }
}

bool pragma_list_rows(Db *db, int kind, const char *arg, void (*emit)(void *, const Value *), void *ud, DbError *err) {
    switch (kind) {
    case PL_TABLE_LIST: return table_list_rows(db, arg, emit, ud, err);
    case PL_DATABASE_LIST:
        emit(ud, (const Value[3]){v_int(0), text("main"), text(db->path ? db->path : "")});
        if (db->temp_used) emit(ud, (const Value[3]){v_int(1), text("temp"), text("")});
        return true;
    case PL_TABLE_INFO:
    case PL_TABLE_XINFO: return pragma_table_info_rows(db, arg, kind == PL_TABLE_XINFO, emit, ud, err);
    case PL_INDEX_LIST: return index_list_rows(db, arg, emit, ud);
    case PL_FOREIGN_KEY_LIST: return fk_list_rows(db, arg, emit, ud);
    case PL_FOREIGN_KEY_CHECK: return fk_check_rows(db, arg, emit, ud, err);
    case PL_FUNCTION_LIST: function_list_rows(emit, ud); return true;
    case PL_COLLATION_LIST:
        for (int i = 0; i < 3; i++) emit(ud, (const Value[2]){v_int(i), text(collation_name(2 - i))}); /* (SQLite's order) */
        return true;
    case PL_COMPILE_OPTIONS: {
        const char *o;
        for (size_t i = 0; (o = compile_option(i)); i++) emit(ud, (const Value[1]){text(o)});
        return true;
    }
    default: return index_info_rows(db, arg, kind == PL_INDEX_XINFO, emit, ud, err);
    }
}
