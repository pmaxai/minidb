/* Transactions on the in-memory catalog (see exec_int.h). */
#include "exec_int.h"
#include "store.h"

#include <string.h>

Table *table_for_write(Db *db, Table *t) {
    table_touch(t); /* a writer changes rows after this */
    if (!db->in_txn || t->txn_new) {
        t->dirty = true;
        return t;
    }
    Table *c = table_clone(t);
    c->dirty = true;
    c->txn_new = true;
    t->txn_dead = true; /* still owned by snap_tables */
    catalog_put(&db->catalog, c);
    return c;
}

void txn_drop_table(Db *db, Table *t) {
    catalog_detach(&db->catalog, t->name);
    if (!db->in_txn || t->txn_new) table_free(t);
    else t->txn_dead = true;
}

static void txn_begin(Db *db) {
    hm_init(&db->snap_tables, true);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        hm_put(&db->snap_tables, t->name, strlen(t->name), t);
    }
    vindex_txn_begin(db);
    db->in_txn = true;
}

void txn_end(Db *db, bool commit) {
    if (!db->in_txn) return;
    size_t it = 0;
    const HmEntry *e;
    if (commit) {
        while (hm_next(&db->snap_tables, &it, &e)) {
            Table *t = e->value;
            if (t->txn_dead) table_free(t);
        }
        hm_free(&db->snap_tables);
        it = 0;
        while (hm_next(&db->catalog.tables, &it, &e)) ((Table *)e->value)->txn_new = false;
    } else {
        while (hm_next(&db->catalog.tables, &it, &e)) {
            Table *t = e->value;
            if (t->txn_new) table_free(t);
        }
        hm_free(&db->catalog.tables);
        db->catalog.tables = db->snap_tables;
        it = 0;
        while (hm_next(&db->catalog.tables, &it, &e)) ((Table *)e->value)->txn_dead = false;
    }
    vindex_txn_end(db, commit);
    db->in_txn = false;
    if (!commit) store_forget(db);
}

bool exec_txn(Db *db, StmtKind kind, uint32_t off, Output *out, DbError *err) {
    if (kind == ST_BEGIN) {
        if (db->in_txn) {
            db_error(err, "transaction_error", off, "cannot start a transaction within a transaction");
            db_error_hint(err, "a transaction is already open; COMMIT or ROLLBACK it first");
            return false;
        }
        txn_begin(db);
    } else {
        if (!db->in_txn) {
            db_error(err, "transaction_error", off, "cannot %s - no transaction is active",
                     kind == ST_COMMIT ? "commit" : "rollback");
            db_error_hint(err, "%s without BEGIN", kind == ST_COMMIT ? "COMMIT" : "ROLLBACK");
            return false;
        }
        txn_end(db, kind == ST_COMMIT);
    }
    out_changes(out, 0);
    return true;
}
