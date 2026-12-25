/* Plain indexes: CREATE [UNIQUE] INDEX, DROP INDEX. Results never depend
 * on them; a unique index is an enforced key (Table.keys), a plain one is
 * only recorded (Table.indexes) until the planner uses indexes. Vector
 * indexes live in vindex.c; all index names share one namespace. */
#include "fts.h"
#include "colindex.h"
#include "xvals.h"
#include "exec_int.h"
#include "store.h"
#include "xindex.h"

#include <stdlib.h>
#include <string.h>

static bool name_eq(const char *a, const char *b) {
    return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0;
}

/* Finds a plain index by name: its table, list and position. */
static bool find_index(Db *db, const char *name, Table **tab, bool *unique, size_t *pos) {
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        for (size_t i = 0; i < t->keys.len; i++) {
            if (t->keys.items[i].name && name_eq(t->keys.items[i].name, name)) {
                *tab = t, *unique = true, *pos = i;
                return true;
            }
        }
        for (size_t i = 0; i < t->indexes.len; i++) {
            if (name_eq(t->indexes.items[i].name, name)) {
                *tab = t, *unique = false, *pos = i;
                return true;
            }
        }
        for (size_t i = 0; i < t->xindexes.len; i++) { /* (pos past both lists) */
            if (name_eq(t->xindexes.items[i].name, name)) {
                *tab = t, *unique = false, *pos = t->indexes.len + i;
                return true;
            }
        }
    }
    return false;
}

bool index_name_used(Db *db, const char *name) {
    Table *t;
    bool u;
    size_t pos;
    return hm_get(&db->vindexes, name, strlen(name), NULL) || find_index(db, name, &t, &u, &pos);
}

const Table *index_table(Db *db, const char *name) {
    Table *t;
    bool u;
    size_t pos;
    const char *of = vindex_table(db, name);
    return of ? catalog_find(&db->catalog, of) : find_index(db, name, &t, &u, &pos) ? t : NULL;
}

static _Thread_local const TableKey *sort_key; /* for cmp_rows (qsort has no context) */

static _Thread_local const Table *sort_table;

static int cmp_rows(const void *a, const void *b) {
    const Row *x = *(Row *const *)a, *y = *(Row *const *)b;
    for (int j = 0; j < sort_key->n; j++) {
        int c = value_compare_coll(x->vals[sort_key->cols[j]], y->vals[sort_key->cols[j]],
                                   key_coll(sort_table, sort_key, j)); /* (UNIQUE … COLLATE NOCASE: 'A' = 'a') */
        if (c) return c;
    }
    return 0;
}

/* Existing rows must already be unique for a new unique index: sort by
 * the key, then compare neighbours (NULLs never clash). */
static bool rows_unique(Db *db, Table *t, const TableKey *k, uint32_t off, DbError *err) {
    size_t n = t->rows.len;
    if (n < 2) return true;
    Row **rows = arena_alloc_raw(&db->stmt_arena, sizeof(Row *) * n);
    memcpy(rows, t->rows.items, sizeof(Row *) * n);
    sort_key = k;
    sort_table = t;
    qsort(rows, n, sizeof(Row *), cmp_rows);
    for (size_t i = 1; i < n; i++) {
        if (cmp_rows(&rows[i - 1], &rows[i]) != 0) continue;
        bool has_null = false;
        for (int j = 0; j < k->n; j++) has_null |= rows[i]->vals[k->cols[j]].type == VT_NULL;
        if (has_null) continue;
        StrBuf cols = {0};
        for (int j = 0; j < k->n; j++) sb_printf(&cols, "%s%s.%s", j ? ", " : "", t->name, t->cols[k->cols[j]].name);
        db_error(err, "unique_violation", off, "UNIQUE constraint failed: %s", sb_cstr(&cols));
        db_error_hint(err, "table %s already has duplicate values in %s", t->name, sb_cstr(&cols));
        sb_free(&cols);
        return false;
    }
    return true;
}

bool exec_create_index(Db *db, IndexDef *d, Output *out, DbError *err) {
    if (!name_allowed(d->name, d->name_off, err)) return false;
    Table *t = table_def_in(db, d->table, d->schema);
    if (!t) return no_table(db, d->schema, d->table, d->table_off, "indexed", err);
    if (t->view_sql) {
        db_error(err, "syntax_error", d->table_off, "views may not be indexed");
        db_error_hint(err, "index the tables the view %s reads", t->name);
        return false;
    }
    if (t->fts) return fts_refuse(t, "indexed", d->table_off, err);
    if (index_name_used(db, d->name)) {
        if (d->if_not_exists) {
            out_changes(out, 0);
            return true;
        }
        return db_error(err, "index_exists", d->name_off, "index %s already exists", d->name);
    }
    t = db_table_in(db, d->table, d->schema); /* (its rows, too) */
    if (!t) return no_table(db, d->schema, d->table, d->table_off, "indexed", err);
    Table *t0 = t;
    uint64_t v0 = t->version;
    t = table_for_write(db, t);
    if (t == t0) { /* a new index changes no rows: the column indexes built stay valid */
        colidx_carry(t, v0);
    }
    if (d->complex) { /* on expressions or with a WHERE: an XIndex */
        if (!xindex_create(db, t, d, err)) return false;
        out_changes(out, 0);
        return true;
    }
    TableKey k = {.cols = xmalloc(sizeof(int) * (size_t)(d->key.n + 1)), .colls = key_colls_dup(d->key.colls, d->key.n),
                  .desc = key_desc_dup(d->desc, d->key.n), .n = d->key.n, .seq = catalog_next_seq()};
    for (int j = 0; j < d->key.n; j++) {
        k.cols[j] = table_find_column(t, d->key.cols[j]);
        if (k.cols[j] < 0) {
            table_key_free(&k);
            db_error(err, "no_such_column", d->key.offs[j], "no such column: %s", d->key.cols[j]);
            column_list_hint(err, t, d->key.cols[j]);
            return false;
        }
    }
    if (d->unique && !rows_unique(db, t, &k, d->name_off, err)) {
        table_key_free(&k);
        return false;
    }
    k.name = xstrndup(d->name, strlen(d->name));
    k.sql = xstrndup(d->sql, strlen(d->sql));
    if (d->unique) vec_push(&t->keys, k);
    else vec_push(&t->indexes, k);
    colidx_make(t, d->unique ? &t->keys.items[t->keys.len - 1] : &t->indexes.items[t->indexes.len - 1]);
    out_changes(out, 0);
    return true;
}

bool drop_plain_index(Db *db, const char *name) {
    Table *t;
    bool unique;
    size_t pos = 0;
    if (!find_index(db, name, &t, &unique, &pos)) return false;
    t = table_for_def(db, t); /* a copy keeps the order of keys */
    if (!unique && pos >= t->indexes.len) {
        size_t i = pos - t->indexes.len;
        xvals_drop(t, t->xindexes.items[i].seq);
        free(t->xindexes.items[i].name);
        free(t->xindexes.items[i].sql);
        memmove(&t->xindexes.items[i], &t->xindexes.items[i + 1], sizeof(XIndex) * (t->xindexes.len - i - 1));
        t->xindexes.len--;
    } else if (unique) {
        xvals_drop(t, t->keys.items[pos].seq);
        table_key_free(&t->keys.items[pos]);
        memmove(&t->keys.items[pos], &t->keys.items[pos + 1], sizeof(TableKey) * (t->keys.len - pos - 1));
        t->keys.len--;
    } else {
        xvals_drop(t, t->indexes.items[pos].seq);
        table_key_free(&t->indexes.items[pos]);
        memmove(&t->indexes.items[pos], &t->indexes.items[pos + 1],
                sizeof(TableKey) * (t->indexes.len - pos - 1));
        t->indexes.len--;
    }
    return true;
}
