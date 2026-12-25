/* Transactions and savepoints on the in-memory catalog (see exec_int.h).
 *
 * Levels: BEGIN (or a SAVEPOINT outside a transaction) opens level 1,
 * whose snapshot of the catalog is db->snap_tables; each SAVEPOINT inside
 * opens the next level with its own snapshot (Savepoint.tables). A table
 * is written in place only at the level that created or copied it
 * (Table.txn_level); otherwise it is copied first (rows shared, Row.refs)
 * and the snapshots keep the old one. A table object lives while the
 * catalog or a snapshot on the stack holds it: popping levels frees the
 * ones nothing holds any more (free_unheld). */
#include "colindex.h"
#include "exec_int.h"
#include "fkey.h"
#include "keyidx.h"
#include "store.h"

#include <stdlib.h>
#include <string.h>

typedef struct Savepoint {
    char *name;        /* NULL: level 1 opened by BEGIN */
    HashMap tables;    /* level ≥ 2: name → Table* at its start */
    HashMap vindexes;  /* level ≥ 2: copies of the vector indexes */
} Savepoint;

static int depth(const Db *db) {
    return (int)db->savepoints.len;
}

int txn_level(const Db *db) { return db->in_txn ? depth(db) : 0; }

void txn_mark_new(Db *db, Table *t) {
    t->txn_level = db->in_txn ? depth(db) : 0;
}

Table *table_for_write(Db *db, Table *t) {
    store_ready(db, t); /* (its rows are changed in memory first) */
    if (!db->in_txn || t->txn_level == depth(db)) {
        uint64_t v0 = t->version;
        table_touch_grown(t, 0); /* a writer changes rows after this (and touches t again) */
        for (int i = 0; i < t->nkeyidx; i++) { /* (no row changed yet: key lookups stay valid) */
            if (t->keyidx[i].version == v0) t->keyidx[i].version = t->version;
        }
        colidx_carry(t, v0); /* (and column indexes: appended rows keep them, too) */
        return t;
    }
    Table *c = table_clone(t);
    /* the copy has t's rows: t's key lookups move to it (t is only a
     * snapshot now; restored, it builds them again; other threads that
     * read t never use them) */
    c->keyidx = t->keyidx;
    c->nkeyidx = t->nkeyidx;
    for (int i = 0; i < c->nkeyidx; i++) {
        c->keyidx[i].version = c->keyidx[i].version == t->version ? c->version : UINT64_MAX; /* (MAX: stale for good) */
    }
    t->keyidx = NULL;
    t->nkeyidx = 0;
    c->txn_level = depth(db);
    catalog_put(&db->catalog, c); /* (a snapshot still holds t) */
    return c;
}

bool table_def_only(const Db *db, const Table *t) { return table_cold(t) && !t->part && db->pager && !db->hub && !t->view_sql && !t->fts; }

Table *table_for_def(Db *db, Table *t) {
    if (!table_def_only(db, t)) return table_for_write(db, t);
    if (db->in_txn && t->txn_level != depth(db)) {
        t = table_shell(t);
        t->txn_level = depth(db);
        catalog_put(&db->catalog, t); /* (a snapshot still holds the other) */
    }
    t->def_hash = ++db->new_defs; /* (the commit gives it its own: until then stand-ins made for the old one do not fit) */
    return t;
}

void txn_drop_table(Db *db, Table *t) {
    catalog_detach(&db->catalog, t->name);
    if (!db->in_txn || t->txn_level == depth(db)) table_free(t); /* no snapshot holds it */
}

/* ---- tables held by the catalog and the snapshots ---- */

static void hold(HashMap *set, const Table *t) {
    hm_put(set, (const char *)&t, sizeof t, (void *)t);
}

static bool held(const HashMap *set, const Table *t) {
    return hm_get(set, (const char *)&t, sizeof t, NULL);
}

/* Frees the tables of `gone` (maps being dropped) that neither the
 * catalog nor a snapshot still on the stack (levels 1..keep) holds. */
static void free_unheld(Db *db, HashMap *const *gone, int ngone, int keep) {
    HashMap live, freed;
    hm_init(&live, false);
    hm_init(&freed, false);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) hold(&live, e->value);
    for (int k = 1; k <= keep; k++) {
        const HashMap *m = k == 1 ? &db->snap_tables : &db->savepoints.items[k - 1]->tables;
        it = 0;
        while (hm_next(m, &it, &e)) hold(&live, e->value);
    }
    for (int g = 0; g < ngone; g++) {
        it = 0;
        while (hm_next(gone[g], &it, &e)) {
            Table *t = e->value;
            if (held(&live, t) || held(&freed, t)) continue;
            hold(&freed, t);
            void *back = NULL;
            if (t->nkeyidx && hm_get(&db->catalog.tables, t->name, strlen(t->name), &back)) keys_return(back, t);
            table_free(t);
        }
    }
    hm_free(&live);
    hm_free(&freed);
}

static void savepoint_free(Savepoint *sp, bool level1) {
    if (!level1) {
        hm_free(&sp->tables);
        vindex_map_free(&sp->vindexes);
    }
    free(sp->name);
    free(sp);
}

/* Drops levels above `keep` from the stack (their snapshots' tables are
 * freed by the caller's free_unheld). */
static void pop_to(Db *db, int keep) {
    while (depth(db) > keep) {
        Savepoint *sp = db->savepoints.items[--db->savepoints.len];
        savepoint_free(sp, db->savepoints.len == 0);
    }
}

/* Level 1: BEGIN (name NULL) or a SAVEPOINT outside a transaction. */
static void txn_begin(Db *db, const char *name) {
    hm_init(&db->snap_tables, true);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        hm_put(&db->snap_tables, t->name, strlen(t->name), t);
    }
    vindex_txn_begin(db);
    Savepoint *sp = xcalloc(1, sizeof *sp);
    sp->name = name ? xstrndup(name, strlen(name)) : NULL;
    vec_push(&db->savepoints, sp);
    db->in_txn = true;
}

void txn_resnap(Db *db) {
    if (!db->in_txn || depth(db) != 1) return;
    /* (the old maps may name tables that are gone) */
    hm_free(&db->snap_tables);
    hm_init(&db->snap_tables, true);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        hm_put(&db->snap_tables, t->name, strlen(t->name), t);
    }
    vindex_map_free(&db->snap_vindexes);
    vindex_txn_begin(db);
}

void txn_end(Db *db, bool commit) {
    if (!db->in_txn) return;
    int n = depth(db);
    HashMap **gone = xmalloc(sizeof *gone * (size_t)(n + 1));
    int ng = 0;
    size_t it = 0;
    const HmEntry *e;
    HashMap old_catalog;
    if (commit) {
        gone[ng++] = &db->snap_tables;
    } else {
        old_catalog = db->catalog.tables;
        db->catalog.tables = db->snap_tables;
        gone[ng++] = &old_catalog;
    }
    for (int k = 2; k <= n; k++) gone[ng++] = &db->savepoints.items[k - 1]->tables;
    free_unheld(db, gone, ng, 0);
    free(gone);
    if (commit) hm_free(&db->snap_tables);
    else hm_free(&old_catalog);
    while (hm_next(&db->catalog.tables, &it, &e)) {
        Table *t = e->value;
        if (t->txn_level) t->txn_level = 0; /* (others may read the tables that did not change) */
    }
    pop_to(db, 0);
    vindex_txn_end(db, commit);
    db->in_txn = false;
    fk_transaction_end(db);
    if (!commit) store_forget(db);
}

bool exec_txn(Db *db, StmtKind kind, uint32_t off, Output *out, DbError *err) {
    if (kind == ST_BEGIN) {
        if (db->in_txn) {
            db_error(err, "transaction_error", off, "cannot start a transaction within a transaction");
            db_error_hint(err, "a transaction is already open; COMMIT or ROLLBACK it first");
            return false;
        }
        txn_begin(db, NULL);
    } else {
        if (!db->in_txn) {
            db_error(err, "transaction_error", off, "cannot %s - no transaction is active",
                     kind == ST_COMMIT ? "commit" : "rollback");
            db_error_hint(err, "%s without BEGIN", kind == ST_COMMIT ? "COMMIT" : "ROLLBACK");
            return false;
        }
        if (kind == ST_COMMIT && !fk_commit_ok(db, err)) return false; /* (the transaction stays open) */
        txn_end(db, kind == ST_COMMIT);
    }
    out_changes(out, 0);
    return true;
}

/* The level of the newest savepoint named `name` (case-insensitive), 0 if none. */
static int find_savepoint(const Db *db, const char *name) {
    for (int k = depth(db); k >= 1; k--) {
        const char *n = db->savepoints.items[k - 1]->name;
        if (n && ascii_casecmp_n(n, strlen(n), name, strlen(name)) == 0) return k;
    }
    return 0;
}

static bool no_such_savepoint(Db *db, const Stmt *st, DbError *err) {
    db_error(err, "transaction_error", st->sp_off, "no such savepoint: %s", st->sp_name);
    StrBuf sb;
    sb_init(&sb);
    int n = 0;
    for (int k = depth(db); k >= 1; k--) {
        const char *name = db->savepoints.items[k - 1]->name;
        if (!name) continue;
        sb_puts(&sb, n++ ? ", " : "open savepoints (newest first): ");
        sb_puts(&sb, name);
    }
    if (!n) sb_puts(&sb, "no savepoint is open; create one with SAVEPOINT name");
    db_error_hint(err, "%s", sb_cstr(&sb));
    sb_free(&sb);
    return false;
}

static const char STMT_SP[] = "minidb_statement"; /* (a statement's own) */

bool exec_savepoint(Db *db, const Stmt *st, Output *out, DbError *err) {
    if (st->kind == ST_SAVEPOINT) {
        if (!db->in_txn) {
            txn_begin(db, st->sp_name); /* RELEASE of this one commits */
        } else {
            Savepoint *sp = xcalloc(1, sizeof *sp);
            sp->name = xstrndup(st->sp_name, strlen(st->sp_name));
            hm_init(&sp->tables, true);
            size_t it = 0;
            const HmEntry *e;
            while (hm_next(&db->catalog.tables, &it, &e)) {
                Table *t = e->value;
                hm_put(&sp->tables, t->name, strlen(t->name), t);
            }
            vindex_map_copy(&sp->vindexes, &db->vindexes);
            vec_push(&db->savepoints, sp);
        }
        out_changes(out, 0);
        return true;
    }
    int k = db->in_txn ? find_savepoint(db, st->sp_name) : 0;
    if (!k) return no_such_savepoint(db, st, err);
    if (st->kind == ST_RELEASE) {
        if (k == 1) { /* the savepoint that began the transaction: commit */
            if (st->sp_name != STMT_SP && !fk_commit_ok(db, err)) return false;
            txn_end(db, true);
            out_changes(out, 0);
            return true;
        }
        HashMap **gone = xmalloc(sizeof *gone * (size_t)(depth(db) + 1));
        int ng = 0;
        for (int j = k; j <= depth(db); j++) gone[ng++] = &db->savepoints.items[j - 1]->tables;
        free_unheld(db, gone, ng, k - 1);
        free(gone);
        pop_to(db, k - 1);
        /* tables made at the released levels are now level k − 1's own */
        size_t it = 0;
        const HmEntry *e;
        while (hm_next(&db->catalog.tables, &it, &e)) {
            Table *t = e->value;
            if (t->txn_level > k - 1) t->txn_level = k - 1;
        }
        out_changes(out, 0);
        return true;
    }
    /* ROLLBACK TO: the catalog as of savepoint k, which stays open */
    const HashMap *snap = k == 1 ? &db->snap_tables : &db->savepoints.items[k - 1]->tables;
    HashMap old_catalog = db->catalog.tables;
    hm_init(&db->catalog.tables, true);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(snap, &it, &e)) {
        Table *t = e->value;
        hm_put(&db->catalog.tables, t->name, strlen(t->name), t);
    }
    HashMap **gone = xmalloc(sizeof *gone * (size_t)(depth(db) + 2));
    int ng = 0;
    gone[ng++] = &old_catalog;
    for (int j = k + 1; j <= depth(db); j++) gone[ng++] = &db->savepoints.items[j - 1]->tables;
    free_unheld(db, gone, ng, k);
    free(gone);
    hm_free(&old_catalog);
    pop_to(db, k);
    vindex_restore(db, k == 1 ? &db->snap_vindexes : &db->savepoints.items[k - 1]->vindexes);
    out_changes(out, 0);
    return true;
}

void txn_stmt_begin(Db *db) {
    Stmt st = {0};
    st.kind = ST_SAVEPOINT;
    st.sp_name = STMT_SP;
    Output scratch;
    out_init(&scratch, NULL, true);
    DbError err = {0};
    exec_savepoint(db, &st, &scratch, &err);
    out_free(&scratch);
}

void txn_stmt_end(Db *db, bool ok) {
    Stmt st = {0};
    st.sp_name = STMT_SP;
    Output scratch;
    out_init(&scratch, NULL, true);
    DbError err = {0};
    if (!ok) {
        st.kind = ST_ROLLBACK_TO;
        exec_savepoint(db, &st, &scratch, &err);
    }
    st.kind = ST_RELEASE;
    exec_savepoint(db, &st, &scratch, &err);
    out_free(&scratch);
}
