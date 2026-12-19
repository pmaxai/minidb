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
 * In a database file the branch list (name, parent, catalog root) is the
 * root tree (store.c, docs/STORAGE.md "Branches"); CREATE / DROP BRANCH
 * write it as a commit of its own. A new branch reuses the source's
 * committed catalog tree and row trees: nothing else is written. */
#include "exec_int.h"
#include "pager.h"
#include "store.h"
#include "strbuf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static Branch *branch_new(const char *name, const char *parent) {
    Branch *b = xcalloc(1, sizeof(Branch));
    b->name = xstrndup(name, strlen(name));
    b->parent = parent ? xstrndup(parent, strlen(parent)) : NULL;
    catalog_init(&b->cat);
    hm_init(&b->vindexes, true);
    return b;
}

void branch_init(Db *db) {
    vec_push(&db->branches, branch_new("main", NULL));
    db->branches.items[0]->id = ++db->branch_ids;
    db->cur_branch = 0;
}

static void branch_free(Branch *b) {
    catalog_free(&b->cat); /* empty for the current branch */
    vindex_map_free(&b->vindexes);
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

static long branch_find(const Db *db, const char *name);

long branch_add(Db *db, const char *name, const char *parent) {
    if (branch_find(db, name) >= 0) return -1;
    vec_push(&db->branches, branch_new(name, parent));
    db->branches.items[db->branches.len - 1]->id = ++db->branch_ids;
    return (long)db->branches.len - 1;
}

static long branch_find(const Db *db, const char *name) {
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
    if ((size_t)k == db->cur_branch) return true;
    Branch *cur = db->branches.items[db->cur_branch];
    Branch *to = db->branches.items[k];
    cur->cat = db->catalog;
    cur->vindexes = db->vindexes;
    cur->cat_root = db->cat_root;
    db->cat_root = to->cat_root;
    db->catalog = to->cat;
    db->vindexes = to->vindexes;
    catalog_init(&to->cat);
    hm_init(&to->vindexes, true);
    db->cur_branch = (size_t)k;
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
    const HashMap *tables, *vindexes;
    branch_state(db, from, &tables, &vindexes);
    Branch *b = branch_new(s->name, db->branches.items[from]->name);
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(tables, &it, &e)) {
        Table *c = table_clone(e->value);
        c->txn_new = c->txn_dead = c->dirty = false;
        catalog_put(&b->cat, c);
    }
    hm_free(&b->vindexes);
    vindex_map_copy(&b->vindexes, vindexes);
    b->cat_root = from == db->cur_branch ? db->cat_root : db->branches.items[from]->cat_root;
    b->id = ++db->branch_ids;
    /* pages of the source written before now are shared from here on */
    b->fork_seq = db->pager ? pager_seq(db->pager) : 0;
    uint64_t old_fork = db->branches.items[from]->fork_seq;
    db->branches.items[from]->fork_seq = b->fork_seq;
    vec_push(&db->branches, b);
    if (!store_write_branches(db, err)) {
        db->branches.len--;
        db->branches.items[from]->fork_seq = old_fork;
        branch_free(b);
        return false;
    }
    return true;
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
    for (size_t i = (size_t)k; i + 1 < db->branches.len; i++) db->branches.items[i] = db->branches.items[i + 1];
    db->branches.len--;
    if (db->cur_branch > (size_t)k) db->cur_branch--;
    if (!store_write_branches(db, err)) {
        /* still in the file: put it back */
        vec_push(&db->branches, b);
        for (size_t i = db->branches.len - 1; i > (size_t)k; i--) db->branches.items[i] = db->branches.items[i - 1];
        db->branches.items[k] = b;
        if (db->cur_branch >= (size_t)k) db->cur_branch++;
        return false;
    }
    branch_free(b);
    store_sweep(db);
    return true;
}

bool exec_branch(Db *db, const Stmt *st, Output *out, DbError *err) {
    const BranchStmt *s = st->branch;
    bool ok;
    if (st->kind == ST_USE_BRANCH) {
        if (db->in_txn) {
            db_error(err, "transaction_error", st->off, "cannot change branches within a transaction");
            db_error_hint(err, "COMMIT or ROLLBACK the open transaction before USE BRANCH");
            return false;
        }
        ok = branch_use(db, s->name, s->name_off, err);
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
