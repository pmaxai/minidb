/* Store: see store.h and docs/STORAGE.md. The session's side: which
 * generation a statement works on, its branch list and catalog. */
#include "store.h"

#include "bigmem.h"
#include "btree.h"
#include "cacheset.h"
#include "catrec.h"
#include "cold_write.h"
#include "codec.h"
#include "exec_int.h"
#include "hub.h"
#include "pager.h"
#include "rows.h"
#include "store_write.h"
#include "temp.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool unreadable(DbError *err, uint32_t off) {
    db_error(err, "internal_error", off, "cannot read the database file: database file is corrupt");
    return false;
}

static bool unwritable(DbError *err) {
    db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot write the database file");
    return false;
}

static Branch *current(const Db *db) { return db->branches.items[db->cur_branch]; }

/* ---- the branch list ---- */

/* The tables and vector indexes of the current branch back into its
 * Branch, and out of it again. */
static void put_aside(Db *db) {
    Branch *cur = current(db);
    cur->cat = db->catalog;
    cur->vindexes = db->vindexes;
    catalog_init(&db->catalog);
    hm_init(&db->vindexes, true);
}

static void take_up(Db *db) {
    Branch *b = current(db);
    db->catalog = b->cat;
    db->vindexes = b->vindexes;
    catalog_init(&b->cat);
    hm_init(&b->vindexes, true);
}

Branch **store_root_branches(const PagerView *v, size_t *n, uint64_t *next_uid) {
    *n = 0;
    Branch **list = NULL;
    if (!v->root_len) { /* a new file: main, no tables */
        list = xcalloc(1, sizeof *list);
        list[0] = branch_new("main", NULL);
        list[0]->uid = 1;
        list[0]->mem_gen = NO_CATALOG;
        *n = 1;
        *next_uid = 2;
        return list;
    }
    Dec d = {v->root, v->root + v->root_len, true};
    Arena a;
    arena_init(&a, 4096);
    uint32_t format = dec_u32(&d);
    *next_uid = (uint64_t)dec_i64(&d);
    uint32_t k = dec_u32(&d);
    bool ok = d.ok && format == STORE_ROOT_FORMAT && k > 0 && k <= (size_t)(d.end - d.p) / 40;
    list = xcalloc(ok ? k : 1, sizeof *list);
    for (uint32_t i = 0; i < k && ok; i++) {
        char *name = dec_str(&d, &a), *parent = dec_str(&d, &a);
        uint64_t uid = (uint64_t)dec_i64(&d), fork = (uint64_t)dec_i64(&d);
        uint32_t root = dec_u32(&d);
        uint64_t gen = (uint64_t)dec_i64(&d);
        uint32_t len = dec_u32(&d);
        ok = d.ok && name && (i == 0 || parent);
        if (!ok) break;
        Branch *b = list[(*n)++] = branch_new(name, parent);
        b->uid = uid;
        b->fork_gen = fork;
        b->cat_root = root;
        b->cat_gen = gen;
        b->cat_len = len;
        b->mem_gen = NO_CATALOG;
    }
    arena_free(&a);
    if (ok) return list;
    for (size_t i = 0; i < *n; i++) branch_free(list[i]);
    free(list);
    return NULL;
}

void store_branch_adopt(Branch *b, Branch *from) {
    catalog_free(&b->cat);
    b->cat = from->cat;
    catalog_init(&from->cat);
    vindex_map_free(&b->vindexes);
    b->vindexes = from->vindexes;
    hm_init(&from->vindexes, true);
    b->mem_gen = from->mem_gen;
    from->mem_gen = NO_CATALOG;
}

/* Brings db->branches up to db->view's root record. Branches that stay
 * keep the tables they have in memory. */
static bool read_branches(Db *db) {
    if (db->branches_gen == db->view.gen) return true;
    size_t n;
    Branch **list = store_root_branches(&db->view, &n, &db->next_uid);
    if (!list) return false;
    uint64_t cur_uid = current(db)->uid;
    put_aside(db);
    size_t cur = SIZE_MAX;
    for (size_t i = 0; i < n; i++) {
        if (list[i]->uid == cur_uid || (cur_uid == 0 && i == 0)) cur = i;
        for (size_t k = 0; k < db->branches.len; k++) {
            if (db->branches.items[k]->uid == list[i]->uid) store_branch_adopt(list[i], db->branches.items[k]);
        }
    }
    if (cur == SIZE_MAX) temps_move(&current(db)->cat, &current(db)->vindexes, &list[0]->cat, &list[0]->vindexes);
    for (size_t i = 0; i < db->branches.len; i++) branch_free(db->branches.items[i]);
    vec_free(&db->branches);
    db->branches.items = list;
    db->branches.len = db->branches.cap = n;
    /* the current branch may be gone: main stands in until USE BRANCH */
    if (cur == SIZE_MAX) db->branch_gone = true, cur = 0;
    db->cur_branch = cur;
    take_up(db);
    db->branches_gen = db->view.gen;
    return true;
}

/* ---- catalogs ---- */

/* A new version of was, whose rows are changed when it is brought up to
 * date. If another thread is reading was's rows from the file just now,
 * the new version reads its own. */
static Table *next_version(Table *was) {
    if (store_table_ready(was)) return table_clone(was);
    CacheSet *cs = cacheset_share(was);
    bool mine = cache_build_trylock(cs); /* (store_ready holds it while reading) */
    Table *t = mine ? table_clone(was) : table_shell(was);
    if (mine) cache_build_unlock(cs);
    cacheset_release(cs);
    return t;
}

/* t, the new definition of the table old, takes over the rows in memory
 * and what was made from them. */
static void move_rows(Table *old, Table *t) {
    if (old->ncols != t->ncols || (!store_table_ready(old) && old->refs > 1) || table_cold(old)) return;
    rows_share(old, t);
    t->caches = cacheset_share(old);
    t->version = old->version;
    t->mem_gen = old->mem_gen;
    t->cold = false;
}

/* The tree and counters of t as directory entry e gives them. */
static void set_tree(Table *t, const DirEntry *e) {
    t->root = e->root;
    t->root_gen = e->root_gen;
    t->root_rows = e->rows;
    t->last_rowid = e->last_rowid;
    table_tree_lock();
    *t->tree = (TableTree){t->tree->refs, e->root, e->root_gen, e->rows, t->log_from + t->log.len};
    table_tree_unlock();
}

/* The table of directory entry e, whose definition is def: the one in
 * memory (was, may be NULL) as it is, brought up to date (a new version
 * if others hold it), or a new one. NULL if damaged. */
static Table *table_from(const DirEntry *e, Dec *def, Table *was, Arena *a) {
    uint64_t hash = catrec_hash(def->p, e->def_len);
    if (was && was->def_hash == hash) {
        if (was->root == e->root && was->root_gen == e->root_gen && was->last_rowid == e->last_rowid) return table_ref(was);
        Table *t = __atomic_load_n(&was->refs, __ATOMIC_ACQUIRE) == 1 ? table_ref(was) : next_version(was);
        set_tree(t, e);
        return t;
    }
    Table *t = catrec_dec_def(def, a);
    if (!t) return NULL;
    t->cold = true;
    t->def_hash = hash;
    table_set_uid(t, e->uid);
    if (was) move_rows(was, t);
    set_tree(t, e);
    return t;
}

bool store_load_branch(Pager *p, const PagerView *v, Branch *b) {
    if (b->mem_gen == b->cat_gen) return true;
    HashMap old = b->cat.tables, vold = b->vindexes; /* by name */
    catalog_init(&b->cat);
    hm_init(&b->vindexes, true);
    HashMap by_uid;
    hm_init(&by_uid, false);
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&old, &it, &he)) {
        Table *t = he->value;
        hm_put(&by_uid, (const char *)&t->uid, sizeof t->uid, t);
    }
    Arena a;
    arena_init(&a, 16 * 1024);
    uint8_t *buf = b->cat_root ? store_read_catalog(p, v, b) : NULL;
    bool ok = buf || !b->cat_root;
    size_t n = 0, ni = 0;
    DirEntry *e = NULL;
    if (buf) {
        Dec d = {buf, buf + b->cat_len, true};
        e = catrec_dec_dir(&d, &a, &n, &ni);
        ok = e != NULL;
        for (size_t i = 0; i < n && ok; i++) {
            Dec def = {d.p, d.p + e[i].def_len, true};
            ok = (size_t)(d.end - d.p) >= e[i].def_len;
            void *was = NULL;
            hm_get(&by_uid, (const char *)&e[i].uid, sizeof e[i].uid, &was);
            Table *t = ok ? table_from(&e[i], &def, was, &a) : NULL;
            ok = t != NULL;
            if (!ok) break;
            catalog_put(&b->cat, t);
            d.p += e[i].def_len;
        }
        ok = ok && vindex_decode(&b->vindexes, &d, &a);
    }
    Catalog was = {.tables = old};
    temps_move(&was, &vold, &b->cat, &b->vindexes); /* (TEMP tables are not in the file: they stay) */
    catalog_free(&was); /* (those that stay were counted again) */
    vindex_map_free(&vold);
    hm_free(&by_uid);
    if (ok) {
        /* (once set they stay: a commit may be reading them) */
        size_t have;
        if (!branch_trees(b, &have)) store_set_trees(b, e, n + ni, b->cat_gen);
        b->mem_gen = b->cat_gen;
    } else {
        b->mem_gen = NO_CATALOG;
    }
    arena_free(&a);
    free(buf);
    return ok;
}

bool store_catalog(Db *db) {
    Branch *b = current(db);
    db->all_ready = false;
    if (db->hub) return hub_catalog(db);
    if (b->mem_gen == b->cat_gen) return true;
    put_aside(db);
    bool ok = store_load_branch(db->pager, &db->view, b);
    take_up(db);
    return ok;
}

/* Everything in memory that a statement on db->view needs, but rows. */
static bool refresh(Db *db) {
    bool list = db->branches_gen != db->view.gen;
    if (!read_branches(db)) return false;
    return (!list && current(db)->mem_gen == current(db)->cat_gen) || store_catalog(db);
}

/* ---- statements ---- */

bool store_open(Db *db, char *errbuf, size_t errlen) {
    db->pager = pager_open(db->path, errbuf, errlen);
    if (!db->pager) return false;
    mem_set_path(db->path);
    current(db)->mem_gen = NO_CATALOG;
    db->branches_gen = 0;
    bool ok = pager_pin_newest(db->pager, &db->view);
    if (ok) {
        ok = read_branches(db);
        pager_unpin(db->pager, db->view.gen);
    }
    if (!ok) snprintf(errbuf, errlen, "database file is corrupt");
    return ok;
}

int store_busy_timeout(void) {
    static _Thread_local int ms = -1;
    if (ms < 0) {
        const char *s = getenv("MINIDB_BUSY_TIMEOUT");
        char *end = NULL;
        long v = s && *s ? strtol(s, &end, 10) : 5000;
        ms = (end && *end) || v < 0 ? 5000 : v > 86400000 ? 86400000 : (int)v;
    }
    return ms;
}

bool store_busy(uint32_t off, DbError *err) {
    db_error(err, "database_busy", off, "the database is busy: another process is writing");
    db_error_hint(err, "another process or connection holds the write lock (waited %d ms); run the statement again",
                  store_busy_timeout());
    return false;
}

bool store_conflict(uint32_t off, DbError *err) {
    db_error(err, "write_conflict", off, "another process has changed the database since this transaction began");
    db_error_hint(err, "ROLLBACK, then run the transaction again: it would overwrite changes it has not seen");
    return false;
}

static bool lock_or_busy(Db *db, uint32_t off, DbError *err) {
    if (pager_lock(db->pager, store_busy_timeout())) {
        db->locked = true;
        return true;
    }
    return store_busy(off, err);
}

static void unlock(Db *db) {
    if (db->locked) pager_unlock(db->pager);
    db->locked = false;
}

static void unpin(Db *db) {
    if (db->pinned) pager_unpin(db->pager, db->pin_gen);
    db->pinned = false;
}

/* Is another branch list or a commit there that db->view has not seen? */
static bool newer(Db *db) {
    PagerView v = {0};
    bool ok = !pager_newer(db->pager, db->view.gen);
    if (!ok && pager_read_newest(db->pager, &v)) ok = v.gen == db->view.gen; /* (one half written) */
    pager_view_free(&v);
    return !ok;
}

/* The newest generation, pinned. */
static bool pin_newest(Db *db) {
    if (db->pinned && db->pin_gen == db->view.gen && !pager_newer(db->pager, db->view.gen)) return true;
    unpin(db);
    db->pinned = pager_pin_newest(db->pager, &db->view);
    db->pin_gen = db->view.gen;
    return db->pinned;
}

bool store_begin(Db *db, bool write, uint32_t off, DbError *err) {
    if (!db->pager || db->reader) return true; /* (a reader: its main session has pinned what it reads) */
    if (db->hub) return hub_begin(db, write, off, err);
    if (db->group.open) return true; /* (the lock is held, the view stays) */
    if (db->in_txn && db->snap_fixed) {
        if (!write || db->locked) return true;
        if (!lock_or_busy(db, off, err)) return false;
        if (!newer(db)) return true;
        unlock(db);
        return store_conflict(off, err);
    }
    if (write && !db->locked && !lock_or_busy(db, off, err)) return false;
    /* rows in memory as of the newest commit: nothing is read from the
     * file, so nothing must be kept from being overwritten */
    if (!db->in_txn && !write && db->all_ready && !pager_newer(db->pager, db->view.gen)) return true;
    bool ok;
    if (db->locked && !db->in_txn) { /* (nobody else commits) */
        unpin(db);
        ok = pager_read_newest(db->pager, &db->view);
    } else {
        ok = pin_newest(db);
    }
    if (!ok || !refresh(db)) {
        db->load_failed = true;
        return unreadable(err, off);
    }
    if (db->in_txn) {
        db->snap_fixed = true;
        txn_resnap(db);
    }
    return true;
}

void store_end(Db *db) {
    if (!db->pager || db->in_txn || db->group.open) return;
    db->snap_fixed = false;
    if (db->hub) hub_end(db);
    else unlock(db);
}

void store_idle(Db *db) {
    if (db->pager && !db->in_txn) unpin(db);
}

/* (mem_gen is set after the rows by store_read_rows, and before root_gen
 * by a commit) */
static bool is_ready(const Table *t) {
    uint64_t root = __atomic_load_n(&t->root_gen, __ATOMIC_ACQUIRE);
    return __atomic_load_n(&t->mem_gen, __ATOMIC_ACQUIRE) >= root && !table_cold(t);
}

bool store_table_ready(const Table *t) { return is_ready(t); }

bool store_all_ready(const Db *db) {
    if (!db->pager) return true;
    const Branch *b = current(db);
    if (b->mem_gen != b->cat_gen || pager_newer(db->pager, db->view.gen)) return false;
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        if (!is_ready(e->value)) return false;
    }
    return true;
}

/* (With a hub, or among readers, other threads may want the same rows of the same table
 * version: one of them reads them.) */
bool store_ready(Db *db, Table *t) {
    if (!db->pager || is_ready(t)) return true;
    if (t->part) return cold_write_complete(db, t);
    if (db->reader && store_read_splits(t)) { /* (its main session reads it on all cores, and this statement waits for that) */
        db->need_serial = db->table_wanted = true;
        return false;
    }
    CacheSet *cs = db_shares(db) ? cacheset_share(t) : NULL;
    if (cs) {
        __atomic_add_fetch(&t->preparing, 1, __ATOMIC_ACQ_REL);
        cache_build_lock(cs);
    }
    bool ok = is_ready(t) || store_read_rows(db, t);
    if (cs) {
        cache_build_unlock(cs);
        if (ok && __atomic_load_n(&cs->searched, __ATOMIC_RELAXED)) indexes_prepare(db, t);
        __atomic_sub_fetch(&t->preparing, 1, __ATOMIC_ACQ_REL);
    }
    cacheset_release(cs);
    if (!ok) {
        db->load_failed = true;
        return false;
    }
    size_t it = 0;
    const HmEntry *e;
    db->all_ready = true;
    while (hm_next(&db->catalog.tables, &it, &e) && db->all_ready) db->all_ready = is_ready(e->value);
    return true;
}

Table *db_table(Db *db, const char *name) {
    Table *t = catalog_find(&db->catalog, name);
    return t && store_ready(db, t) ? t : NULL;
}

bool schema_mismatch(const Table *t, char schema) { return t && schema && t->temp != (schema == 't'); }

Table *db_table_in(Db *db, const char *name, char schema) {
    Table *t = db_table(db, name);
    return schema_mismatch(t, schema) ? NULL : t;
}

Table *table_def_in(Db *db, const char *name, char schema) {
    Table *t = catalog_find(&db->catalog, name);
    return schema_mismatch(t, schema) ? NULL : t;
}

const char *schema_prefix(char schema) { return schema == 'm' ? "main." : schema == 't' ? "temp." : ""; }

uint64_t store_count(Db *db, Table *t) {
    if (t->part && !store_ready(db, t)) return 0;
    return db->pager && !is_ready(t) ? t->root_rows : t->rows.len;
}

typedef struct PointCtx {
    Table *t;
    Arena *a;
} PointCtx;

static bool point_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    PointCtx *pc = ud;
    Dec d = {data, data + len, true};
    Value *vals = arena_alloc(pc->a, sizeof(Value) * ((size_t)pc->t->ncols + 1));
    for (int i = 0; i < pc->t->ncols; i++) vals[i] = stored_value(&d, pc->a, &pc->t->cols[i]);
    if (d.ok) table_insert_rowid(pc->t, vals, rowid);
    return d.ok;
}

Table *store_point(Db *db, Table *t, int64_t rowid) {
    Table *one = db->point;
    if (!one || db->point_uid != t->uid || one->def_hash != t->def_hash) {
        if (one) table_free(one);
        one = db->point = table_shell(t);
        db->point_uid = t->uid;
        one->uid = one->root = 0; /* a table of its own, with nothing to read from the file */
        one->root_gen = 0;
        one->cold = false;
    }
    if (one->rows.len) row_unref(one->rows.items[0]);
    one->rows.len = 0;
    table_touch(one);
    PointCtx pc = {one, &db->stmt_arena};
    if (bt_get(db->pager, t->root, rowid, point_row, &pc)) return one;
    db->load_failed = true;
    return NULL;
}

/* ---- commits ---- */

/* Tables made since the last commit get their identity in the file. */
void store_name_tables(Catalog *cat, uint64_t *next_uid) {
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&cat->tables, &it, &he)) {
        Table *t = he->value;
        if (!t->uid && !t->temp) table_set_uid(t, (*next_uid)++);
    }
}

/* Writes the branch list, the current branch's changes if changed, and
 * without dropped. The data of indexes that were made waits for
 * store_save_indexes (indexes: this is it). */
static bool write_state(Db *db, bool changed, Branch *dropped, bool indexes) {
    bool *ch = xcalloc(db->branches.len + 1, sizeof(bool));
    ch[db->cur_branch] = changed;
    StoreCommit c = {.pager = db->pager, .view = &db->view, .branches = db->branches.items, .n = db->branches.len,
                     .changed = changed ? ch : NULL, .dropped = dropped, .next_uid = db->next_uid,
                     .index_later = indexes ? NULL : &db->index_built, .indexes = indexes, .stop = db->stop, .stop_ud = db->stop_ud};
    put_aside(db);
    bool ok = store_write(&c);
    take_up(db);
    if (ok) db->branches_gen = db->view.gen;
    free(ch);
    return ok;
}

bool store_commit(Db *db, DbError *err) {
    if (!db->pager || !db->dirty) return true;
    if (db->hub) return hub_commit(db, err);
    uint64_t next_uid = db->next_uid;
    store_name_tables(&db->catalog, &db->next_uid);
    if (write_state(db, true, NULL, false)) {
        db->dirty = false;
        if (!db->all_ready) db->all_ready = store_all_ready(db); /* (tables this process made were never read) */
        return true;
    }
    db->next_uid = next_uid; /* (the tables in memory go: store_reset) */
    return unwritable(err);
}

/* ---- indexes in the file ---- */

const DirEntry *store_index(const Db *db, const Table *t, uint64_t seq) {
    if (!db->pager || !t->uid) return NULL;
    const Branch *b = db->hub ? db->hub_branch : current(db->main ? db->main : db);
    size_t n = 0;
    const DirEntry *e = b ? branch_trees(b, &n) : NULL;
    for (size_t i = 0; e && i < n; i++) {
        if (e[i].owner == t->uid && e[i].seq == seq) return &e[i];
    }
    return NULL;
}

bool store_pin_view(Db *db) {
    if (!db->pager) return false;
    if (db->pinned && db->pin_gen == db->view.gen) return true;
    if (db->pinned || !pager_pin_gen(db->pager, db->view.gen)) return false;
    db->pinned = true;
    db->pin_gen = db->view.gen;
    /* (pinned first, then still the newest: nothing was reused) */
    if (!pager_newer(db->pager, db->view.gen)) return true;
    unpin(db);
    return false;
}

bool store_all_steady(Db *db) {
    if (!db->pager) return true;
    const Branch *b = current(db);
    if (b->mem_gen != b->cat_gen || pager_newer(db->pager, db->view.gen)) return false;
    bool ready = true;
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&db->catalog.tables, &it, &e)) {
        const Table *t = e->value;
        if (t->part || t->partial) return false; /* (some of its rows are a transaction's) */
        ready = ready && is_ready(t);
    }
    return ready || store_pin_view(db);
}

typedef struct Changed {
    bool (*row)(void *ud, int64_t rowid, const uint8_t *data, uint32_t len);
    bool (*keep)(void *ud, uint64_t rows, int64_t max); /* NULL: not asked for */
    void *ud;
    size_t left;
} Changed;

static bool changed_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    Changed *c = ud;
    return c->left && c->left-- && c->row(c->ud, rowid, data, len);
}

static bool keep_rows(void *ud, uint64_t n, int64_t max) {
    const Changed *c = ud;
    return !c->keep || c->keep(c->ud, n, max);
}

bool store_delta_rows(Db *db, const Table *t, uint64_t gen, size_t max,
                      bool (*row)(void *ud, int64_t rowid, const uint8_t *data, uint32_t len),
                      bool (*keep)(void *ud, uint64_t rows, int64_t max_rowid), void *ud) {
    Changed c = {row, keep, ud, max};
    BtTree tree = {t->root, t->root_gen, t->root_rows};
    BtDelta cb = {.row = changed_row, .keep = keep_rows, .ud = &c};
    return bt_delta(db->pager, &tree, gen, &cb);
}

bool store_changed_rows(Db *db, const Table *t, uint64_t gen, size_t max,
                        bool (*row)(void *ud, int64_t rowid, const uint8_t *data, uint32_t len), void *ud) {
    return store_delta_rows(db, t, gen, max, row, NULL, ud);
}

static bool any_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    (void)rowid, (void)data, (void)len;
    size_t *n = ud;
    return ++*n > 0;
}

bool store_index_old(Db *db, const Table *t, const DirEntry *e) {
    const uint64_t worth = bt_worth(bt_descent(db->pager, t->root), t->root_rows);
    const size_t age = store_index_age(t->root_rows), most = worth < age ? (size_t)worth : age;
    size_t n = 0;
    return !store_changed_rows(db, t, e->src_gen, most, any_row, &n) && n == most;
}

void store_save_indexes(Db *db, bool (*stop)(void *ud), void *ud) {
    db->index_built = false;
    if (!db->pager || db->hub || db->in_txn || db->locked || db->dirty || !pager_lock_aside(db->pager)) return;
    db->stop = stop;
    db->stop_ud = ud;
    if (!pager_newer(db->pager, db->view.gen) && !write_state(db, true, NULL, true)) db->index_built = stop && stop(ud);
    db->stop = NULL;
    pager_unlock(db->pager);
}

void store_forget(Db *db) { db->dirty = false; }

void store_reset(Db *db) {
    if (!db->pager) return;
    unpin(db);
    if (db->hub) hub_reset(db);
    Catalog was = db->catalog;
    HashMap vwas = db->vindexes;
    catalog_init(&db->catalog);
    hm_init(&db->vindexes, true);
    temps_move(&was, &vwas, &db->catalog, &db->vindexes);
    catalog_free(&was);
    vindex_map_free(&vwas);
    current(db)->mem_gen = NO_CATALOG;
    db->all_ready = false;
    db->dirty = false;
}

/* ---- branches ---- */

/* After a commit inside a transaction (CREATE and DROP BRANCH are not part
 * of it): the transaction goes on from the new generation, whose tables
 * are the same. */
static void repin(Db *db) {
    if (!db->pinned) return;
    unpin(db);
    db->pinned = pager_pin_newest(db->pager, &db->view);
    db->pin_gen = db->view.gen;
}

bool store_branch_create(Db *db, Branch *b, size_t from, DbError *err) {
    if (!db->pager) {
        vec_push(&db->branches, b);
        return true;
    }
    Branch *src = db->branches.items[from];
    if (db->hub) {
        bool ok = hub_branch_create(db, b->name, src->name, err);
        if (ok) branch_free(b); /* (the session has a new list) */
        return ok;
    }
    uint64_t old_fork = src->fork_gen;
    b->uid = db->next_uid++;
    b->cat_root = src->cat_root;
    b->cat_gen = src->cat_gen;
    b->cat_len = src->cat_len;
    b->mem_gen = NO_CATALOG;
    /* every page of the source is shared from here on */
    b->fork_gen = src->fork_gen = db->view.gen;
    vec_push(&db->branches, b);
    if (write_state(db, false, NULL, false)) {
        repin(db);
        return true;
    }
    db->branches.len--;
    db->next_uid--;
    src->fork_gen = old_fork;
    return unwritable(err);
}

bool store_branch_drop(Db *db, size_t k, DbError *err) {
    Branch *b = db->branches.items[k];
    if (db->hub) return hub_branch_drop(db, b->name, err);
    for (size_t i = k; i + 1 < db->branches.len; i++) db->branches.items[i] = db->branches.items[i + 1];
    db->branches.len--;
    if (db->cur_branch > k) db->cur_branch--;
    if (!db->pager) return true;
    if (write_state(db, false, b, false)) {
        repin(db);
        return true;
    }
    /* still in the file: put it back */
    db->branches.len++;
    for (size_t i = db->branches.len - 1; i > k; i--) db->branches.items[i] = db->branches.items[i - 1];
    db->branches.items[k] = b;
    if (db->cur_branch >= k) db->cur_branch++;
    return unwritable(err);
}

void store_close(Db *db) {
    if (db->pager && !db->hub) pager_close(db->pager);
    db->pager = NULL;
    pager_view_free(&db->view);
}
