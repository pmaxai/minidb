/* Store: see store.h and docs/STORAGE.md. */
#include "store.h"

#include "btree.h"
#include "catrec.h"
#include "codec.h"
#include "exec_int.h"
#include "pager.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define ROOT_FORMAT 3
#define NO_CATALOG UINT64_MAX /* Branch.mem_gen: nothing read yet */

static bool unreadable(DbError *err, uint32_t off) {
    db_error(err, "internal_error", off, "cannot read the database file: database file is corrupt");
    return false;
}

static bool unwritable(DbError *err) {
    db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot write the database file");
    return false;
}

static Branch *current(const Db *db) { return db->branches.items[db->cur_branch]; }

/* ---- the root record: the branch list ----
 * u32 ROOT_FORMAT, i64 next identity, u32 count, then per branch (main
 * first) name, parent (NULL for main), i64 identity, i64 fork generation,
 * u32 first page, i64 generation and u32 length of its catalog record. */

static void enc_root(const Db *db, StrBuf *sb) {
    enc_u32(sb, ROOT_FORMAT);
    enc_i64(sb, (int64_t)db->next_uid);
    enc_u32(sb, (uint32_t)db->branches.len);
    for (size_t i = 0; i < db->branches.len; i++) {
        const Branch *b = db->branches.items[i];
        enc_str(sb, b->name);
        enc_str(sb, b->parent);
        enc_i64(sb, (int64_t)b->uid);
        enc_i64(sb, (int64_t)b->fork_gen);
        enc_u32(sb, b->cat_root);
        enc_i64(sb, (int64_t)b->cat_gen);
        enc_u32(sb, b->cat_len);
    }
}

/* The branch object in memory for identity uid, taken off the list. */
static Branch *take_branch(Db *db, uint64_t uid) {
    for (size_t i = 0; i < db->branches.len; i++) {
        Branch *b = db->branches.items[i];
        if (!b || (b->uid != uid && !(i == 0 && b->uid == 0 && uid == 1))) continue; /* (main before the first read) */
        db->branches.items[i] = NULL;
        return b;
    }
    return NULL;
}

/* Another branch becomes the current one (tables swapped as USE does). */
static void put_aside(Db *db) {
    Branch *cur = current(db);
    cur->cat = db->catalog;
    cur->vindexes = db->vindexes;
    catalog_init(&db->catalog);
    hm_init(&db->vindexes, true);
}

/* Brings db->branches up to db->view's root record. Branches that stay
 * keep the tables they have in memory. */
static bool read_branches(Db *db) {
    if (db->branches_gen == db->view.gen) return true;
    if (db->view.root_len == 0) { /* a new file: main, no tables */
        Branch *b = db->branches.items[0];
        b->uid = 1;
        b->mem_gen = 0;
        db->next_uid = 2;
        db->branches_gen = db->view.gen;
        return true;
    }
    Dec d = {db->view.root, db->view.root + db->view.root_len, true};
    Arena a;
    arena_init(&a, 4096);
    uint32_t format = dec_u32(&d);
    uint64_t next_uid = (uint64_t)dec_i64(&d);
    uint32_t n = dec_u32(&d);
    bool ok = d.ok && format == ROOT_FORMAT && n > 0 && n <= (size_t)(d.end - d.p) / 40;
    uint64_t cur_uid = current(db)->uid;
    put_aside(db);
    struct Branch **list = xcalloc((size_t)n + 1, sizeof *list);
    size_t cur = SIZE_MAX, k = 0;
    for (uint32_t i = 0; i < n && ok; i++) {
        char *name = dec_str(&d, &a), *parent = dec_str(&d, &a);
        uint64_t uid = (uint64_t)dec_i64(&d), fork = (uint64_t)dec_i64(&d);
        uint32_t root = dec_u32(&d);
        uint64_t gen = (uint64_t)dec_i64(&d);
        uint32_t len = dec_u32(&d);
        if (!d.ok || !name || (i > 0 && !parent)) {
            ok = false;
            break;
        }
        Branch *b = take_branch(db, uid);
        if (!b) b = branch_new(name, parent), b->mem_gen = NO_CATALOG;
        if (uid == cur_uid || (cur_uid == 0 && i == 0)) cur = i;
        b->uid = uid;
        b->fork_gen = fork;
        b->cat_root = root;
        b->cat_gen = gen;
        b->cat_len = len;
        list[k++] = b;
    }
    arena_free(&a);
    for (size_t i = 0; i < db->branches.len; i++) {
        if (db->branches.items[i]) branch_free(db->branches.items[i]);
    }
    if (!k) list[k++] = branch_new("main", NULL); /* (damaged; there is always one) */
    vec_free(&db->branches);
    db->branches.items = list;
    db->branches.len = k;
    db->branches.cap = (size_t)n + 1;
    /* the current branch may be gone: main stands in until USE BRANCH */
    if (cur == SIZE_MAX || cur >= k) db->branch_gone = true, cur = 0;
    db->cur_branch = cur;
    Branch *b = current(db);
    db->catalog = b->cat;
    db->vindexes = b->vindexes;
    catalog_init(&b->cat);
    hm_init(&b->vindexes, true);
    if (!ok) return false;
    db->next_uid = next_uid;
    db->branches_gen = db->view.gen;
    return true;
}

/* ---- the catalog of the current branch ---- */

/* The bytes of b's catalog record (malloc'd); NULL if damaged. */
static uint8_t *read_catalog(Db *db, const Branch *b) {
    if (b->cat_len > (uint64_t)db->view.page_count * PAGE_SIZE) return NULL;
    uint8_t *buf = xmalloc((size_t)b->cat_len + 1);
    if (pager_read_chain(db->pager, b->cat_root, buf, b->cat_len)) return buf;
    free(buf);
    return NULL;
}

static void set_trees(Branch *b, const DirEntry *e, size_t n, uint64_t gen) {
    free(b->trees);
    b->trees = xmalloc(sizeof(DirEntry) * (n + 1));
    if (n) memcpy(b->trees, e, sizeof(DirEntry) * n);
    b->ntrees = n;
    b->trees_gen = gen;
}

/* b->trees as of b's current catalog record. */
static bool branch_trees(Db *db, Branch *b) {
    if (b->trees && b->trees_gen == b->cat_gen) return true;
    if (!b->cat_root) {
        set_trees(b, NULL, 0, b->cat_gen);
        return true;
    }
    uint8_t *buf = read_catalog(db, b);
    if (!buf) return false;
    Arena a;
    arena_init(&a, 4096);
    Dec d = {buf, buf + b->cat_len, true};
    size_t n;
    DirEntry *e = catrec_dec_dir(&d, &a, &n);
    if (e) set_trees(b, e, n, b->cat_gen);
    arena_free(&a);
    free(buf);
    return e != NULL;
}

bool store_branch_trees(Db *db, Branch *b) { return branch_trees(db, b); }

/* old and t are the same table in the file: t (its new definition) takes
 * over the rows in memory and what was made from them. */
static void move_rows(Table *old, Table *t) {
    if (old->cold || old->ncols != t->ncols) return;
    t->rows.items = old->rows.items, t->rows.len = old->rows.len, t->rows.cap = old->rows.cap;
    memset(&old->rows, 0, sizeof old->rows);
    t->vcache = old->vcache, old->vcache = NULL;
    t->colcache = old->colcache, old->colcache = NULL;
    t->version = old->version;
    t->mem_gen = old->mem_gen;
    t->cold = false;
}

bool store_catalog(Db *db) {
    Branch *b = current(db);
    db->all_ready = false;
    if (b->mem_gen == b->cat_gen) return true;
    if (!b->cat_root) {
        catalog_free(&db->catalog);
        catalog_init(&db->catalog);
        vindex_free_all(db);
        hm_init(&db->vindexes, true);
        set_trees(b, NULL, 0, b->cat_gen);
        b->mem_gen = b->cat_gen;
        return true;
    }
    uint8_t *buf = read_catalog(db, b);
    if (!buf) return false;
    Arena a;
    arena_init(&a, 16 * 1024);
    Dec d = {buf, buf + b->cat_len, true};
    size_t n;
    DirEntry *e = catrec_dec_dir(&d, &a, &n);
    bool ok = e != NULL;
    HashMap old = db->catalog.tables; /* by name; tables that stay move over */
    catalog_init(&db->catalog);
    HashMap by_uid;
    hm_init(&by_uid, false);
    size_t it = 0;
    const HmEntry *he;
    while (hm_next(&old, &it, &he)) {
        Table *t = he->value;
        hm_put(&by_uid, (const char *)&t->uid, sizeof t->uid, t);
    }
    for (size_t i = 0; i < n && ok; i++) {
        if ((size_t)(d.end - d.p) < e[i].def_len) {
            ok = false;
            break;
        }
        Dec def = {d.p, d.p + e[i].def_len, true};
        uint64_t hash = catrec_hash(d.p, e[i].def_len);
        d.p += e[i].def_len;
        void *v = NULL;
        Table *was = hm_get(&by_uid, (const char *)&e[i].uid, sizeof e[i].uid, &v) ? v : NULL, *t = was;
        if (!was || was->def_hash != hash) {
            t = catrec_dec_def(&def, &a);
            if (!t) {
                ok = false;
                break;
            }
            t->cold = true;
            t->def_hash = hash;
            t->uid = e[i].uid;
            if (was) move_rows(was, t);
        }
        if (was) {
            hm_remove(&by_uid, (const char *)&was->uid, sizeof was->uid, NULL);
            hm_remove(&old, was->name, strlen(was->name), NULL);
            if (t != was) table_free(was);
        }
        t->root = e[i].root;
        t->root_gen = e[i].root_gen;
        t->root_rows = e[i].rows;
        t->last_rowid = e[i].last_rowid;
        t->dirty = false;
        catalog_put(&db->catalog, t);
    }
    it = 0;
    while (hm_next(&old, &it, &he)) table_free(he->value); /* dropped meanwhile */
    hm_free(&old);
    hm_free(&by_uid);
    ok = ok && vindex_decode(db, &d, &a);
    if (ok) {
        set_trees(b, e, n, b->cat_gen);
        b->mem_gen = b->cat_gen;
    } else {
        b->mem_gen = NO_CATALOG;
    }
    arena_free(&a);
    free(buf);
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
    current(db)->mem_gen = NO_CATALOG;
    bool ok = pager_pin_newest(db->pager, &db->view);
    if (ok) {
        ok = read_branches(db);
        pager_unpin(db->pager, db->view.gen);
    }
    if (!ok) snprintf(errbuf, errlen, "database file is corrupt");
    return ok;
}

static int busy_timeout(void) {
    static int ms = -1;
    if (ms < 0) {
        const char *s = getenv("MINIDB_BUSY_TIMEOUT");
        char *end = NULL;
        long v = s && *s ? strtol(s, &end, 10) : 5000;
        ms = (end && *end) || v < 0 ? 5000 : v > 86400000 ? 86400000 : (int)v;
    }
    return ms;
}

static bool lock_or_busy(Db *db, uint32_t off, DbError *err) {
    if (pager_lock(db->pager, busy_timeout())) {
        db->locked = true;
        return true;
    }
    db_error(err, "database_busy", off, "the database is busy: another process is writing");
    db_error_hint(err, "another process or connection holds the write lock (waited %d ms); run the statement again",
                  busy_timeout());
    return false;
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
    if (!db->pager) return true;
    if (db->in_txn && db->snap_fixed) {
        if (!write || db->locked) return true;
        if (!lock_or_busy(db, off, err)) return false;
        if (!newer(db)) return true;
        unlock(db);
        db_error(err, "write_conflict", off, "another process has changed the database since this transaction began");
        db_error_hint(err, "ROLLBACK, then run the transaction again: it would overwrite changes it has not seen");
        return false;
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
    if (!db->pager || db->in_txn) return;
    db->snap_fixed = false;
    unlock(db);
}

void store_idle(Db *db) {
    if (db->pager && !db->in_txn) unpin(db);
}

static bool is_ready(const Table *t) { return !t->cold && t->mem_gen >= t->root_gen; }

bool store_ready(Db *db, Table *t) {
    if (!db->pager || is_ready(t)) return true;
    if (!store_read_rows(db, t)) {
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

uint64_t store_count(const Db *db, const Table *t) { return db->pager && !is_ready(t) ? t->root_rows : t->rows.len; }

typedef struct PointCtx {
    Table *t;
    Arena *a;
} PointCtx;

static bool point_row(void *ud, int64_t rowid, const uint8_t *data, uint32_t len) {
    PointCtx *pc = ud;
    Dec d = {data, data + len, true};
    Value *vals = arena_alloc(pc->a, sizeof(Value) * ((size_t)pc->t->ncols + 1));
    for (int i = 0; i < pc->t->ncols && d.p < d.end; i++) vals[i] = dec_value(&d, pc->a);
    if (d.ok) table_insert_rowid(pc->t, vals, rowid);
    return d.ok;
}

Table *store_point(Db *db, Table *t, int64_t rowid) {
    Table *one = t->one;
    if (!one) {
        one = t->one = table_clone(t); /* (cold: no rows) */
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

/* ---- commit ---- */

/* Which pages the current branch may not free: those other branches still
 * have. Pages written after its last fork are its own; for older ones the
 * other branches' trees of the same table are looked up. */
typedef struct ShareCtx {
    Pager *p;
    uint64_t fork_gen;
    VEC(PageNo) roots;
} ShareCtx;

static bool page_shared(void *ud, PageNo page, bool chain, int64_t key, uint64_t gen) {
    const ShareCtx *s = ud;
    if (gen > s->fork_gen) return false;
    for (size_t i = 0; i < s->roots.len; i++) {
        if (bt_holds(s->p, s->roots.items[i], page, chain, key)) return true;
    }
    return false;
}

/* The trees of table uid in every branch but b; false if one is damaged. */
static bool other_trees(Db *db, const Branch *b, uint64_t uid, ShareCtx *s) {
    s->p = db->pager;
    s->fork_gen = b->fork_gen;
    s->roots.len = 0;
    for (size_t i = 0; i < db->branches.len; i++) {
        Branch *o = db->branches.items[i];
        if (o == b) continue;
        if (!branch_trees(db, o)) return false;
        for (size_t k = 0; k < o->ntrees; k++) {
            const DirEntry *e = &o->trees[k];
            if (e->uid != uid || !e->root) continue;
            bool have = false;
            for (size_t j = 0; j < s->roots.len && !have; j++) have = s->roots.items[j] == e->root;
            if (!have) vec_push(&s->roots, e->root);
        }
    }
    return true;
}

static bool free_tree(Db *db, const Branch *b, uint64_t uid, PageNo root) {
    ShareCtx s = {0};
    BtShare sh = {page_shared, &s};
    bool ok = other_trees(db, b, uid, &s) && bt_free(db->pager, root, s.roots.len ? &sh : NULL);
    vec_free(&s.roots);
    return ok;
}

static bool free_catalog(Db *db, const Branch *b) {
    for (size_t i = 0; i < db->branches.len; i++) {
        const Branch *o = db->branches.items[i];
        if (o != b && o->cat_root == b->cat_root) return true;
    }
    return !b->cat_root || pager_free_chain(db->pager, b->cat_root);
}

static int by_int64(const void *a, const void *b) {
    int64_t x = *(const int64_t *)a, y = *(const int64_t *)b;
    return (x > y) - (x < y);
}

/* First position ≥ from whose rowid is ≥ rowid (steps doubling from from:
 * the changed rowids are looked up in ascending order). */
static size_t find_rowid(const Table *t, size_t from, int64_t rowid) {
    size_t n = t->rows.len, step = 1, lo = from, hi = from;
    while (hi < n && t->rows.items[hi]->rowid < rowid) {
        lo = hi + 1;
        hi += step;
        step *= 2;
    }
    if (hi > n) hi = n;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (t->rows.items[mid]->rowid < rowid) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

typedef VEC(BtChange) ChangeVec;

/* Encoded changes on their way into a tree, applied in batches of ~32 MB
 * (a whole table encoded at once took as much memory again as its rows). */
typedef struct Writer {
    Pager *p;
    const BtShare *sh;
    BtTree tree;
    ChangeVec ch;
    VEC(size_t) off;
    StrBuf sb;
} Writer;

static bool writer_flush(Writer *w) {
    for (size_t i = 0; i < w->ch.len; i++) {
        if (!w->ch.items[i].del) w->ch.items[i].data = (const uint8_t *)w->sb.buf + w->off.items[i];
    }
    bool ok = bt_apply(w->p, &w->tree, w->ch.items, w->ch.len, w->sh, &w->tree);
    w->ch.len = w->off.len = 0;
    sb_clear(&w->sb);
    return ok;
}

static bool writer_put(Writer *w, const Table *t, const Row *r) {
    enum { BATCH_BYTES = 32 << 20 };
    size_t at = w->sb.len;
    vec_push(&w->off, at);
    for (int c = 0; c < t->ncols; c++) enc_value(&w->sb, r->vals[c]);
    vec_push(&w->ch, ((BtChange){r->rowid, false, NULL, (uint32_t)(w->sb.len - at)}));
    return w->sb.len < BATCH_BYTES || writer_flush(w);
}

/* Writes the changes of a dirty table: the rows its log names, or a new
 * tree from all rows when most changed. */
static bool write_table(Db *db, const Table *t, BtTree *out) {
    Branch *b = current(db);
    ShareCtx s = {0};
    BtShare sh = {page_shared, &s};
    *out = (BtTree){t->root, t->root_gen, t->root_rows};
    bool fresh = !t->uid || t->log_all || (!t->root && t->rows.len);
    if (!fresh && !t->log.len) return true;
    if (t->uid && db->branches.len > 1 && !other_trees(db, b, t->uid, &s)) return false;
    const BtShare *share = s.roots.len ? &sh : NULL;
    Writer w = {.p = db->pager, .sh = share, .tree = *out};
    sb_init(&w.sb);
    bool ok = true;
    if (fresh) {
        if (t->root) ok = bt_free(db->pager, t->root, share);
        w.tree = (BtTree){0, pager_next_gen(db->pager), 0};
        for (size_t i = 0; i < t->rows.len && ok; i++) ok = writer_put(&w, t, t->rows.items[i]);
    } else {
        int64_t *log = t->log.items;
        size_t pos = 0;
        bool sorted = true;
        for (size_t i = 1; i < t->log.len && sorted; i++) sorted = log[i - 1] < log[i];
        if (!sorted) qsort(log, t->log.len, sizeof *log, by_int64);
        /* (one change, or rows added at the end: found without a search) */
        if (t->rows.len > t->log.len && t->rows.items[t->rows.len - t->log.len]->rowid == log[0]) pos = t->rows.len - t->log.len;
        for (size_t i = 0; i < t->log.len && ok; i++) {
            if (i && log[i] == log[i - 1]) continue;
            pos = find_rowid(t, pos, log[i]);
            if (pos < t->rows.len && t->rows.items[pos]->rowid == log[i]) {
                ok = writer_put(&w, t, t->rows.items[pos]);
            } else {
                vec_push(&w.off, w.sb.len);
                vec_push(&w.ch, ((BtChange){log[i], true, NULL, 0}));
            }
        }
    }
    ok = ok && writer_flush(&w);
    *out = w.tree;
    vec_free(&w.ch);
    vec_free(&w.off);
    sb_free(&w.sb);
    vec_free(&s.roots);
    return ok;
}

/* The changed tables' trees, and the trees of dropped tables freed. */
static bool write_trees(Db *db, Table **ts, DirEntry *e, size_t n, bool *changed) {
    Branch *b = current(db);
    for (size_t i = 0; i < n; i++) {
        Table *t = ts[i];
        BtTree tree = {t->root, t->root_gen, t->root_rows};
        if (t->dirty && !write_table(db, t, &tree)) return false;
        if (!t->uid) t->uid = db->next_uid++; /* (after write_table: nothing in the file yet) */
        *changed |= tree.root != t->root || tree.gen != t->root_gen;
        e[i] = (DirEntry){t->uid, tree.root, tree.gen, tree.rows, t->last_rowid, 0};
    }
    for (size_t k = 0; k < b->ntrees; k++) {
        bool there = false;
        for (size_t i = 0; i < n && !there; i++) there = e[i].uid == b->trees[k].uid;
        if (there) continue;
        *changed = true;
        if (!free_tree(db, b, b->trees[k].uid, b->trees[k].root)) return false;
    }
    return true;
}

static int by_table_seq(const void *a, const void *b) {
    const Table *x = *(Table *const *)a, *y = *(Table *const *)b;
    return (x->seq > y->seq) - (x->seq < y->seq);
}

/* The catalog record: the directory, the definitions, the vector indexes. */
static void enc_catalog(Db *db, Table **ts, DirEntry *e, size_t n, uint64_t *hashes, StrBuf *sb) {
    StrBuf defs;
    sb_init(&defs);
    for (size_t i = 0; i < n; i++) {
        size_t at = defs.len;
        catrec_enc_def(&defs, ts[i]);
        e[i].def_len = (uint32_t)(defs.len - at);
        hashes[i] = catrec_hash(defs.buf + at, defs.len - at);
    }
    catrec_enc_dir(sb, e, n);
    if (defs.len) sb_append(sb, defs.buf, defs.len);
    vindex_encode(db, sb);
    sb_free(&defs);
}

static bool same_catalog(Db *db, const Branch *b, const StrBuf *sb) {
    if (!b->cat_root || b->cat_len != sb->len) return false;
    uint8_t *buf = read_catalog(db, b);
    bool same = buf && memcmp(buf, sb->buf, sb->len) == 0;
    free(buf);
    return same;
}

/* Writes the root record and makes the running commit durable. */
static bool commit_root(Db *db) {
    StrBuf sb;
    sb_init(&sb);
    enc_root(db, &sb);
    bool ok = pager_commit(db->pager, &db->view, sb.buf, (uint32_t)sb.len);
    if (ok) db->branches_gen = db->view.gen;
    else pager_rollback(db->pager);
    sb_free(&sb);
    return ok;
}

bool store_commit(Db *db, DbError *err) {
    if (!db->pager || !db->dirty) return true;
    Branch *b = current(db);
    size_t n = 0, it = 0;
    Table **ts = xmalloc(sizeof(Table *) * (db->catalog.tables.len + 1));
    const HmEntry *he;
    while (hm_next(&db->catalog.tables, &it, &he)) ts[n++] = he->value;
    if (n > 1) qsort(ts, n, sizeof *ts, by_table_seq);
    DirEntry *e = xcalloc(n + 1, sizeof *e);
    uint64_t *hashes = xcalloc(n + 1, sizeof *hashes);
    uint64_t next_uid = db->next_uid;
    Branch was = *b;
    bool changed = false;
    bool ok = pager_begin(db->pager, &db->view) && branch_trees(db, b) && write_trees(db, ts, e, n, &changed);
    if (ok) {
        StrBuf sb;
        sb_init(&sb);
        enc_catalog(db, ts, e, n, hashes, &sb);
        if (!changed && same_catalog(db, b, &sb)) { /* (an UPDATE of no row, IF NOT EXISTS, …) */
            pager_rollback(db->pager);
        } else {
            ok = free_catalog(db, b);
            b->cat_len = (uint32_t)sb.len;
            b->cat_root = ok ? pager_write_chain(db->pager, (const uint8_t *)sb.buf, sb.len) : 0;
            b->cat_gen = pager_next_gen(db->pager);
            ok = b->cat_root && commit_root(db);
        }
        sb_free(&sb);
    }
    if (ok) {
        for (size_t i = 0; i < n; i++) {
            Table *t = ts[i];
            t->root = e[i].root;
            t->root_gen = e[i].root_gen;
            t->root_rows = e[i].rows;
            t->def_hash = hashes[i];
            t->log.len = 0;
            t->log_all = false;
            if (t->dirty) t->mem_gen = db->view.gen;
            t->dirty = false;
        }
        if (b->cat_gen != was.cat_gen) set_trees(b, e, n, b->cat_gen);
        b->mem_gen = b->cat_gen;
        db->dirty = false;
    } else {
        pager_rollback(db->pager);
        b->cat_root = was.cat_root;
        b->cat_gen = was.cat_gen;
        b->cat_len = was.cat_len;
        db->next_uid = next_uid;
        unwritable(err);
    }
    free(ts);
    free(e);
    free(hashes);
    return ok;
}

void store_forget(Db *db) { db->dirty = false; }

void store_reset(Db *db) {
    if (!db->pager) return;
    unpin(db);
    catalog_free(&db->catalog);
    catalog_init(&db->catalog);
    vindex_free_all(db);
    hm_init(&db->vindexes, true);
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
    uint64_t old_fork = src->fork_gen;
    b->uid = db->next_uid++;
    b->cat_root = src->cat_root;
    b->cat_gen = src->cat_gen;
    b->cat_len = src->cat_len;
    b->mem_gen = NO_CATALOG;
    /* every page of the source is shared from here on */
    b->fork_gen = src->fork_gen = db->view.gen;
    vec_push(&db->branches, b);
    if (pager_begin(db->pager, &db->view) && commit_root(db)) {
        repin(db);
        return true;
    }
    pager_rollback(db->pager);
    db->branches.len--;
    db->next_uid--;
    src->fork_gen = old_fork;
    return unwritable(err);
}

bool store_branch_drop(Db *db, size_t k, DbError *err) {
    Branch *b = db->branches.items[k];
    bool ok = true;
    if (db->pager) {
        ok = branch_trees(db, b) && pager_begin(db->pager, &db->view);
        for (size_t i = 0; i < b->ntrees && ok; i++) ok = free_tree(db, b, b->trees[i].uid, b->trees[i].root);
        ok = ok && free_catalog(db, b);
    }
    if (ok) {
        for (size_t i = k; i + 1 < db->branches.len; i++) db->branches.items[i] = db->branches.items[i + 1];
        db->branches.len--;
        if (db->cur_branch > k) db->cur_branch--;
        if (!db->pager) return true;
        if (commit_root(db)) {
            repin(db);
            return true;
        }
        /* still in the file: put it back */
        db->branches.len++;
        for (size_t i = db->branches.len - 1; i > k; i--) db->branches.items[i] = db->branches.items[i - 1];
        db->branches.items[k] = b;
        if (db->cur_branch >= k) db->cur_branch++;
    } else {
        pager_rollback(db->pager);
    }
    return unwritable(err);
}

void store_close(Db *db) {
    if (db->pager) pager_close(db->pager);
    db->pager = NULL;
    pager_view_free(&db->view);
}
