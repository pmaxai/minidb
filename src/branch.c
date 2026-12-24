/* Branches (stage 10): CREATE / USE / DROP BRANCH and minidb_branches.
 *
 * Every Db has branch 0, main. The current branch's tables and vector
 * indexes are Db.catalog and Db.vindexes, so no other module knows about
 * branches; USE BRANCH swaps them with the target's. A new branch copies
 * each table with table_clone: schema copied, rows shared (Row.refs, rows
 * are immutable), so no row data is copied.
 *
 * Branch operations are not part of a transaction: CREATE BRANCH copies
 * the committed state (the BEGIN snapshot inside a transaction), and
 * ROLLBACK does not undo CREATE or DROP BRANCH.
 *
 * In a database file the branch list is the root record of every commit
 * (store.c, docs/STORAGE.md "Branches"); CREATE / DROP BRANCH are commits
 * of their own. A new branch names the source's catalog record: nothing
 * else is written. */
#include "cacheset.h"
#include "cold_write.h"
#include "exec_int.h"
#include "store.h"
#include "strbuf.h"
#include "temp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

Branch *branch_new(const char *name, const char *parent) {
    Branch *b = xcalloc(1, sizeof(Branch));
    b->refs = 1;
    b->name = xstrndup(name, strlen(name));
    b->parent = parent ? xstrndup(parent, strlen(parent)) : NULL;
    catalog_init(&b->cat);
    hm_init(&b->vindexes, true);
    return b;
}

void branch_init(Db *db) {
    vec_push(&db->branches, branch_new("main", NULL));
    db->cur_branch = 0;
}

void branch_free(Branch *b) {
    catalog_free(&b->cat); /* empty for the current branch */
    vindex_map_free(&b->vindexes);
    free(b->trees);
    free(b->name);
    free(b->parent);
    free(b);
}

void branch_free_all(Db *db) {
    for (size_t i = 0; i < db->branches.len; i++) branch_free(db->branches.items[i]);
    vec_free(&db->branches);
}

bool db_use_branch(Db *db, const char *name, char *errbuf, size_t errlen) {
    DbError err = {0};
    if (branch_use(db, name, 0, &err)) return true;
    db_error_default_hint(&err);
    snprintf(errbuf, errlen, "%s (%s)", err.message, err.hint);
    return false;
}

const char *branch_current(const Db *db) {
    return db->branches.items[db->cur_branch]->name;
}

long branch_find(const Db *db, const char *name) {
    for (size_t i = 0; i < db->branches.len; i++) {
        const char *n = db->branches.items[i]->name;
        if (ascii_casecmp_n(n, strlen(n), name, strlen(name)) == 0) return (long)i;
    }
    return -1;
}

/* The hint of no_such_branch / branch_exists: closest name and the list. */
static void branch_hint(Db *db, DbError *err, const char *want) {
    NameHint h;
    name_hint_init(&h, want);
    for (size_t i = 0; i < db->branches.len; i++) name_hint_add(&h, db->branches.items[i]->name);
    name_hint_set(&h, err, "branches");
}

static bool no_such_branch(Db *db, DbError *err, const char *name, uint32_t off) {
    db_error(err, "no_such_branch", off, "no such branch: %s", name);
    branch_hint(db, err, name);
    return false;
}

bool branch_use(Db *db, const char *name, uint32_t off, DbError *err) {
    long k = branch_find(db, name);
    if (k < 0) return no_such_branch(db, err, name, off);
    db->branch_gone = false;
    db->all_ready = false;
    if ((size_t)k == db->cur_branch) return true;
    Branch *cur = db->branches.items[db->cur_branch];
    Branch *to = db->branches.items[k];
    cur->cat = db->catalog;
    cur->vindexes = db->vindexes;
    db->catalog = to->cat;
    db->vindexes = to->vindexes;
    catalog_init(&to->cat);
    hm_init(&to->vindexes, true);
    db->cur_branch = (size_t)k;
    temps_move(&cur->cat, &cur->vindexes, &db->catalog, &db->vindexes);
    return true;
}

/* The committed tables and vector indexes of branch k. */
static void branch_state(Db *db, size_t k, const HashMap **tables, const HashMap **vindexes) {
    if (k != db->cur_branch) {
        *tables = &db->branches.items[k]->cat.tables;
        *vindexes = &db->branches.items[k]->vindexes;
    } else if (db->in_txn) {
        *tables = &db->snap_tables;
        *vindexes = &db->snap_vindexes;
    } else {
        *tables = &db->catalog.tables;
        *vindexes = &db->vindexes;
    }
}

static bool branch_create(Db *db, const BranchStmt *s, DbError *err) {
    if (branch_find(db, s->name) >= 0) {
        db_error(err, "branch_exists", s->name_off, "branch %s already exists", s->name);
        StrBuf sb;
        sb_init(&sb);
        for (size_t i = 0; i < db->branches.len; i++) {
            sb_puts(&sb, i ? ", " : "choose another name; branches: ");
            sb_puts(&sb, db->branches.items[i]->name);
        }
        db_error_hint(err, "%s", sb_cstr(&sb));
        sb_free(&sb);
        return false;
    }
    size_t from = db->cur_branch;
    if (s->from) {
        long k = branch_find(db, s->from);
        if (k < 0) return no_such_branch(db, err, s->from, s->from_off);
        from = (size_t)k;
    }
    Branch *b = branch_new(s->name, db->branches.items[from]->name);
    if (!db->pager) { /* (in a file, USE BRANCH reads the tables: store_load.c shares rows in memory) */
        const HashMap *tables, *vindexes;
        branch_state(db, from, &tables, &vindexes);
        size_t it = 0;
        const HmEntry *e;
        while (hm_next(tables, &it, &e)) {
            if (((const Table *)e->value)->temp) continue; /* (the session's, on whatever branch it is) */
            Table *c = table_clone(e->value);
            cacheset_release(c->caches); /* (the branches change apart) */
            c->caches = NULL;
            c->txn_level = 0;
            catalog_put(&b->cat, c);
        }
        hm_free(&b->vindexes);
        vindex_map_copy_stored(&b->vindexes, vindexes);
    }
    if (store_branch_create(db, b, from, err)) return true;
    branch_free(b);
    return false;
}

static bool branch_drop(Db *db, const BranchStmt *s, DbError *err) {
    long k = branch_find(db, s->name);
    if (k < 0) return s->if_exists ? true : no_such_branch(db, err, s->name, s->name_off);
    if (k == 0 || (size_t)k == db->cur_branch) {
        db_error(err, "transaction_error", s->name_off, "cannot drop branch %s: it is %s", db->branches.items[k]->name,
                 k == 0 ? "the main branch" : "the current branch");
        if (k == 0) {
            db_error_hint(err, "main cannot be dropped; drop another branch");
        } else {
            db_error_hint(err, "USE BRANCH main (or another branch) first, then DROP BRANCH %s",
                          db->branches.items[k]->name);
        }
        return false;
    }
    Branch *b = db->branches.items[k];
    bool shared = db->hub != NULL; /* (then the session has a new list, b is gone) */
    if (!store_branch_drop(db, (size_t)k, err)) return false;
    if (!shared) branch_free(b);
    return true;
}

bool exec_branch(Db *db, const Stmt *st, Output *out, DbError *err) {
    const BranchStmt *s = st->branch;
    bool ok;
    if (!cold_write_complete_all(db)) {
        db->load_failed = true;
        return db_error(err, "internal_error", st->off, "cannot read the database file: database file is corrupt");
    }
    if (st->kind == ST_USE_BRANCH) {
        if (db->in_txn) {
            db_error(err, "transaction_error", st->off, "cannot change branches within a transaction");
            db_error_hint(err, "COMMIT or ROLLBACK the open transaction before USE BRANCH");
            return false;
        }
        ok = branch_use(db, s->name, s->name_off, err);
        if (ok && db->pager && !store_catalog(db)) {
            db->load_failed = true;
            ok = db_error(err, "internal_error", st->off, "cannot read the database file: database file is corrupt");
        }
    } else if (st->kind == ST_CREATE_BRANCH) {
        ok = branch_create(db, s, err);
    } else {
        ok = branch_drop(db, s, err);
    }
    if (ok) out_changes(out, 0);
    return ok;
}

Table *branches_table(Db *db) {
    Table *t = table_new("minidb_branches");
    table_add_column(t, "name", "TEXT");
    table_add_column(t, "parent", "TEXT");
    for (size_t i = 0; i < db->branches.len; i++) {
        const Branch *b = db->branches.items[i];
        Value vals[2] = {v_text(b->name, (uint32_t)strlen(b->name)),
                         b->parent ? v_text(b->parent, (uint32_t)strlen(b->parent)) : v_null()};
        table_insert(t, vals);
    }
    return t;
}
