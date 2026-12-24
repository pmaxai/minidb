/* sqlite_sequence: the largest rowid that each AUTOINCREMENT table ever had
 * (Table.last_rowid), as a table made when it is read. INSERT, UPDATE and
 * DELETE change it as in SQLite ("DELETE FROM sqlite_sequence WHERE name =
 * 't'" lets an emptied table count from 1 again; the dumps of SQLite's shell
 * end with such statements): they run on the table made for them, and what is
 * there afterwards is given to the tables. A table counts on from the largest
 * rowid it has, whatever is written. */
#include "exec_int.h"
#include "store.h"

#include <stdlib.h>
#include <string.h>

static const char SEQUENCE[] = "sqlite_sequence";

static bool same(const char *a, const char *b) { return ascii_casecmp_n(a, strlen(a), b, strlen(b)) == 0; }

static int by_seq(const void *a, const void *b) {
    const Table *x = *(Table *const *)a, *y = *(Table *const *)b;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

typedef VEC(Table *) Tables;

/* The AUTOINCREMENT tables of a schema, the oldest first. */
static Tables counted(Db *db, bool temp) {
    Tables v = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        if (t->autoinc && t->temp == temp) vec_push(&v, t);
    }
    if (v.len > 1) qsort(v.items, v.len, sizeof *v.items, by_seq);
    return v;
}

/* Which schema's: temp's if it has one (*yes false: schema 't' has none). */
static bool of_temp(Db *db, char schema, bool *yes) {
    Tables v = {0};
    if (schema != 'm') v = counted(db, true);
    const bool temp = v.len > 0;
    vec_free(&v);
    *yes = temp || schema != 't';
    return temp;
}

Table *sequence_table(Db *db, char schema) {
    bool yes;
    const bool temp = of_temp(db, schema, &yes);
    if (!yes) return NULL;
    Table *out = table_new(SEQUENCE);
    table_add_column(out, "name", "");
    table_add_column(out, "seq", "");
    Tables ts = counted(db, temp);
    for (size_t i = 0; i < ts.len; i++) { /* (once a table had a row) */
        const Table *t = ts.items[i];
        if (!t->last_rowid && !t->rows.len) continue;
        const Value vals[2] = {v_text(t->name, (uint32_t)strlen(t->name)), v_int(t->last_rowid)};
        table_insert(out, vals);
    }
    vec_free(&ts);
    return out;
}

bool sequence_open(Db *db, const char *table, char schema) {
    if (!same(table, SEQUENCE)) return false;
    Table *t = sequence_table(db, schema);
    if (!t) return false;
    t->temp = schema != 'm' && of_temp(db, schema, &(bool){false});
    txn_mark_new(db, t);
    catalog_put(&db->catalog, t);
    return true;
}

/* The number in the last row for the table, or 0. (A table with rows has a
 * line even if that was deleted: an inserted one comes after it.) */
static int64_t written(const Table *rows, const char *name) {
    for (size_t i = rows->rows.len; i-- > 0;) {
        const Value *v = rows->rows.items[i]->vals;
        if (v[0].type != VT_TEXT || v[0].n != strlen(name) || memcmp(v[0].u.s, name, v[0].n) != 0) continue;
        return v[1].type == VT_INT ? v[1].u.i : 0;
    }
    return 0;
}

void sequence_close(Db *db, bool keep) {
    Table *rows = catalog_find(&db->catalog, SEQUENCE);
    Tables ts = {0};
    if (keep) ts = counted(db, rows->temp);
    for (size_t i = 0; i < ts.len; i++) {
        const int64_t n = written(rows, ts.items[i]->name);
        if (n == ts.items[i]->last_rowid) continue;
        Table *t = table_for_write(db, ts.items[i]);
        t->last_rowid = n;
        table_reset_last_rowid(t); /* (not below its rows) */
        table_touch(t);
    }
    vec_free(&ts);
    txn_drop_table(db, rows);
}
