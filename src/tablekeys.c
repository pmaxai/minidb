/* The constraints of a CREATE TABLE as the table keeps them: its keys (PRIMARY
 * KEY and UNIQUE, each once), CHECKs, NOT NULLs, defaults and generated
 * columns. All strings are copies that belong to the table. */
#include "dml.h"
#include "exec_int.h"
#include "labels.h"
#include "parser.h"

#include <stdlib.h>
#include <string.h>

/* A key on the same columns with the same collations. */
static TableKey *same_key(Table *t, const TableKey *k) {
    for (size_t i = 0; i < t->keys.len; i++) {
        TableKey *o = &t->keys.items[i];
        bool same = o->n == k->n;
        for (int j = 0; j < k->n && same; j++) same = o->cols[j] == k->cols[j] && key_coll(t, o, j) == key_coll(t, k, j);
        if (same) return o;
    }
    return NULL;
}

/* key (owned from now on) for t; one that is there already is not made
 * twice, as in SQLite. */
static bool add_key(Table *t, TableKey *key, uint32_t off, DbError *err) {
    TableKey *twin = same_key(t, key);
    if (!twin) {
        vec_push(&t->keys, *key);
        return true;
    }
    twin->primary |= key->primary;
    const bool other = key->conflict != OC_NONE && twin->conflict != OC_NONE && key->conflict != twin->conflict;
    if (twin->conflict == OC_NONE) twin->conflict = key->conflict;
    table_key_free(key);
    return !other || db_error(err, "syntax_error", off, "conflicting ON CONFLICT clauses specified");
}

/* A PRIMARY KEY (b, b, a) WITHOUT ROWID is one of (b, a). */
static void drop_twins(const Table *t, TableKey *key) {
    int n = 0;
    for (int j = 0; j < key->n; j++) {
        bool there = false;
        for (int i = 0; i < n && !there; i++) there = key->cols[i] == key->cols[j] && key_coll(t, key, i) == key_coll(t, key, j);
        if (there) continue;
        key->cols[n] = key->cols[j];
        if (key->colls) key->colls[n] = key->colls[j];
        if (key->desc) key->desc[n] = key->desc[j];
        n++;
    }
    key->n = n;
}

/* The PRIMARY KEY and UNIQUE constraints; *late: the one to add at last. */
static bool set_keys(Table *t, const CreateTable *c, TableKey *late, DbError *err) {
    bool have_pk = false;
    for (int k = 0; k < c->nkeys; k++) {
        const KeyDef *kd = &c->keys[k];
        if (kd->primary) {
            if (have_pk) {
                return db_error(err, "syntax_error", kd->offs[0], "table %s has more than one primary key",
                                t->name);
            }
            have_pk = true;
        }
        TableKey key = {.cols = xmalloc(sizeof(int) * (size_t)kd->n), .colls = key_colls_dup(kd->colls, kd->n), .desc = key_desc_dup(kd->descs, kd->n),
                        .n = kd->n, .primary = kd->primary, .conflict = kd->conflict, .seq = catalog_next_seq()};
        t->conflicts |= kd->conflict != OC_NONE;
        for (int j = 0; j < kd->n; j++) {
            key.cols[j] = table_find_column(t, kd->cols[j]);
            if (key.cols[j] < 0) {
                table_key_free(&key);
                return db_error(err, "no_such_column", kd->offs[j], "no such column: %s", kd->cols[j]);
            }
        }
        const char *ty = t->cols[key.cols[0]].decl_type;
        bool last = false;
        if (kd->primary && t->norowid) {
            for (int j = 0; j < kd->n; j++) t->cols[key.cols[j]].not_null = true;
            t->ipk_conflict = kd->conflict;
            if (kd->n == 1 && !kd->desc && ascii_casecmp_n(ty, strlen(ty), "INTEGER", 7) == 0) last = true;
            if (last) { /* (its COLLATE is forgotten there) */
                free(key.colls);
                key.colls = NULL;
            }
        } else if (kd->primary && kd->n == 1 && !kd->desc && ascii_casecmp_n(ty, strlen(ty), "INTEGER", 7) == 0) {
            t->ipk = key.cols[0]; /* rowid alias: unique through the rowid */
            t->ipk_conflict = kd->conflict;
            table_key_free(&key);
            continue;
        } else if (kd->primary && c->strict) {
            for (int j = 0; j < kd->n; j++) t->cols[key.cols[j]].not_null = true;
        }
        if (last) {
            *late = key;
            continue;
        }
        if (!add_key(t, &key, kd->offs[0], err)) return false;
    }
    return have_pk || !t->norowid || db_error(err, "syntax_error", c->norowid - 1, "PRIMARY KEY missing on table %s", t->name);
}

/* Stores the constraints of a CREATE TABLE in the new table t. */
bool table_set_constraints(Table *t, const CreateTable *c, DbError *err) {
    for (int i = 0; i < c->ncols; i++) {
        const ColumnDef *cd = &c->cols[i];
        t->cols[i].not_null = cd->not_null;
        t->cols[i].nn_conflict = cd->nn_conflict;
        t->conflicts |= cd->nn_conflict != OC_NONE;
        if (cd->default_sql) t->cols[i].default_sql = xstrndup(cd->default_sql, strlen(cd->default_sql));
        if (cd->gen_sql) {
            if (cd->default_sql) {
                return db_error(err, "syntax_error", cd->gen_off, "generated column %s cannot have a default value",
                                cd->name);
            }
            t->cols[i].gen_sql = xstrndup(cd->gen_sql, strlen(cd->gen_sql));
            t->cols[i].gen_stored = cd->gen_stored;
            if (!column_track_model(&t->cols[i], cd->gen_off, err)) return false;
        }
    }
    for (int i = 0; i < c->ncols; i++) { /* AUTOINCREMENT: only on the INTEGER PRIMARY KEY (checked below) */
        t->autoinc = t->autoinc || c->cols[i].autoinc;
    }
    if (c->norowid && t->autoinc) return db_error(err, "syntax_error", c->norowid - 1, "AUTOINCREMENT not allowed on WITHOUT ROWID tables");
    t->norowid = c->norowid != 0;
    TableKey late = {0}; /* (SQLite makes the index of an INTEGER PRIMARY KEY WITHOUT ROWID last) */
    if (!set_keys(t, c, &late, err)) {
        if (late.n) table_key_free(&late);
        return false;
    }
    if (late.n) {
        late.seq = catalog_next_seq();
        if (!add_key(t, &late, c->norowid - 1, err)) return false;
    }
    for (size_t k = 0; k < t->keys.len && t->norowid; k++) {
        if (t->keys.items[k].primary) drop_twins(t, &t->keys.items[k]);
    }
    for (int i = 0; i < c->ncols; i++) {
        if (c->cols[i].autoinc && i != t->ipk) {
            return db_error(err, "syntax_error", c->cols[i].off, "AUTOINCREMENT is only allowed on an INTEGER PRIMARY KEY");
        }
    }
    if (c->nchecks) {
        t->checks = xmalloc(sizeof *t->checks * (size_t)c->nchecks);
        for (int i = 0; i < c->nchecks; i++) t->checks[i] = (TableCheck){xstrndup(c->checks[i], strlen(c->checks[i])), c->check_cols[i]};
        t->nchecks = c->nchecks;
    }
    return true;
}
