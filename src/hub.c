#include "hub.h"

#include "distance.h"
#include "exec_int.h"
#include "ivf_int.h"
#include "pager.h"
#include "store.h"
#include "store_write.h"
#include "threads.h"
#include "vcache_int.h"

#include <errno.h>
#include <pthread.h>
#include <string.h>
#include <time.h>

typedef struct State {
    Branch **b;
    size_t n;
    uint64_t next_uid;
    uint64_t seq;      /* every state has its own number; larger = later */
    uint64_t list_seq; /* the state that last changed which branches there are */
} State;

typedef VEC(Branch *) BranchVec;

/* A session as minidb_sessions shows it. */
typedef struct Session {
    struct Session *next;
    Db *db;
    int64_t id;
    char branch[256];
    int in_txn;
    int64_t statements, last_us; /* when its last statement ended; 0 = one is running */
} Session;

struct Hub {
    char *path;
    Pager *pager;
    pthread_mutex_t mu; /* everything below */
    pthread_cond_t writer_cv, flush_cv;
    State durable, head;
    PagerView view;     /* the generation of durable */
    uint64_t seq;       /* the last state number given */
    uint64_t epoch;     /* counts lost heads (a write failed) */
    VEC(uint64_t) lost; /* per lost head: the last state that did become durable */
    bool writer;        /* a session is the writer */
    bool flushing;      /* a session writes to the file */
    bool file_locked;
    bool draining;      /* no new writer: another process waits for the lock */
    int64_t not_before; /* then the lock is taken again from this time on (µs) */
    Session *sessions;
    int64_t last_id;
};

static int64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* ---- branch objects ---- */

static Branch *hold(Branch *b) {
    b->refs++;
    return b;
}

/* Lets go of a branch object; it is freed by free_dead after the lock
 * (freeing a big table takes a while). */
static void drop(Branch *b, BranchVec *dead) {
    if (--b->refs == 0) {
        b->refs = 1;
        vec_push(dead, b);
    }
}

static void free_dead(BranchVec *dead) {
    for (size_t i = 0; i < dead->len; i++) branch_free(dead->items[i]);
    vec_free(dead);
}

static void drop_list(State *s, BranchVec *dead) {
    for (size_t i = 0; i < s->n; i++) drop(s->b[i], dead);
    free(s->b);
    s->b = NULL;
    s->n = 0;
}

static Branch **copy_list(const State *s, size_t room) {
    Branch **l = xcalloc(s->n + room + 1, sizeof *l);
    for (size_t i = 0; i < s->n; i++) l[i] = hold(s->b[i]);
    return l;
}

static Branch *by_uid(const State *s, uint64_t uid) {
    for (size_t i = 0; i < s->n; i++) {
        if (s->b[i]->uid == uid) return s->b[i];
    }
    return NULL;
}

/* A new object for a branch: name and identity of b, no tables. */
static Branch *shell(const Branch *b) {
    Branch *c = branch_new(b->name, b->parent);
    c->uid = b->uid;
    c->fork_gen = b->fork_gen;
    c->cat_root = b->cat_root;
    c->cat_gen = b->cat_gen;
    c->cat_len = b->cat_len;
    c->mem_gen = NO_CATALOG;
    return c;
}

/* c gets references to the tables in from, and the vector indexes. */
static void share_tables(Branch *c, const HashMap *tables, const HashMap *vindexes) {
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(tables, &it, &e)) catalog_put(&c->cat, table_ref(e->value));
    hm_free(&c->vindexes);
    vindex_map_copy(&c->vindexes, vindexes);
}

/* A copy of b with other file pages (page = where its catalog record is,
 * from f) and its own list of tables. */
static Branch *with_record(const Branch *b, const Branch *f) {
    Branch *c = shell(f);
    share_tables(c, &b->cat.tables, &b->vindexes);
    if (f->trees) store_set_trees(c, f->trees, f->ntrees, f->trees_gen);
    c->mem_gen = b->mem_gen;
    return c;
}

/* ---- the file ---- */

/* h->view has moved to a generation another process committed: both
 * states become what the file has. Branches that did not change keep
 * their objects' tables; the others start from the tables in memory when
 * they are first used (store_load_branch). */
static bool read_state(Hub *h, BranchVec *dead) {
    State s = {0};
    s.b = store_root_branches(&h->view, &s.n, &s.next_uid);
    if (!s.b) return false;
    for (size_t i = 0; i < s.n; i++) {
        const Branch *was = by_uid(&h->durable, s.b[i]->uid);
        if (!was || was->mem_gen == NO_CATALOG) continue;
        share_tables(s.b[i], &was->cat.tables, &was->vindexes);
        s.b[i]->mem_gen = was->mem_gen;
    }
    s.seq = s.list_seq = ++h->seq;
    drop_list(&h->durable, dead);
    drop_list(&h->head, dead);
    h->durable = s;
    h->head = s;
    h->head.b = copy_list(&s, 0);
    return true;
}

/* Brings the states up to other processes' commits. Without the file lock
 * more may follow at any moment. */
static bool catch_up(Hub *h, BranchVec *dead) {
    if (h->view.gen && (h->file_locked || !pager_newer(h->pager, h->view.gen))) return true;
    uint64_t gen = h->view.gen;
    if (!pager_pin_newest(h->pager, &h->view)) return false;
    bool ok = h->view.gen == gen || read_state(h, dead);
    pager_unpin(h->pager, h->view.gen);
    return ok;
}

typedef enum { DONE, FAILED, AGAIN /* another process committed meanwhile */ } Outcome;

/* b's catalog (not its rows) in memory. Lock held; b is in a state. */
static Outcome load(Hub *h, Branch *b) {
    if (b->mem_gen == b->cat_gen) return DONE;
    if (!pager_pin_gen(h->pager, h->view.gen)) return FAILED;
    Outcome o = AGAIN;
    if (h->file_locked || !pager_newer(h->pager, h->view.gen)) {
        o = store_load_branch(h->pager, &h->view, b) ? DONE : FAILED;
    }
    pager_unpin(h->pager, h->view.gen);
    return o;
}

/* ---- sessions taking a state ---- */

/* The session's list of branches (without tables) as state s has it. */
static void take_list(Db *db, const State *s, uint64_t cur_uid) {
    for (size_t i = 0; i < db->branches.len; i++) branch_free(db->branches.items[i]);
    db->branches.len = 0;
    db->cur_branch = 0;
    bool found = false;
    for (size_t i = 0; i < s->n; i++) {
        vec_push(&db->branches, shell(s->b[i]));
        if (s->b[i]->uid == cur_uid) db->cur_branch = i, found = true;
    }
    if (!found) db->branch_gone = true; /* (main stands in until USE BRANCH) */
    db->hub_list = s->list_seq;
}

/* The session's catalog becomes branch b's. */
static void take_tables(Db *db, Branch *b, BranchVec *dead) {
    if (db->hub_branch == b) return;
    VEC(Table *) old = {0};
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(&b->cat.tables, &it, &e)) {
        Table *t = e->value;
        Table *was = catalog_find(&db->catalog, t->name);
        if (was == t) continue;
        if (was) {
            catalog_detach(&db->catalog, t->name); /* (its name may be written otherwise) */
            vec_push(&old, was);
        }
        catalog_put(&db->catalog, table_ref(t));
    }
    if (db->catalog.tables.len != b->cat.tables.len) { /* tables that are gone */
        VEC(Table *) gone = {0};
        it = 0;
        while (hm_next(&db->catalog.tables, &it, &e)) {
            const Table *t = e->value;
            if (catalog_find(&b->cat, t->name) != t) vec_push(&gone, e->value);
        }
        for (size_t i = 0; i < gone.len; i++) {
            catalog_detach(&db->catalog, gone.items[i]->name);
            vec_push(&old, gone.items[i]);
        }
        vec_free(&gone);
    }
    vindex_free_all(db);
    vindex_map_copy(&db->vindexes, &b->vindexes);
    if (db->hub_branch) drop(db->hub_branch, dead);
    db->hub_branch = hold(b);
    /* (freed after the lock, with the branch objects) */
    Branch *bin = NULL;
    for (size_t i = 0; i < old.len; i++) {
        if (!bin) bin = branch_new("", NULL);
        char key[24];
        int n = snprintf(key, sizeof key, "%zu", i);
        hm_put(&bin->cat.tables, key, (size_t)n, old.items[i]);
    }
    if (bin) vec_push(dead, bin);
    vec_free(&old);
}

/* The session sees state s from now on (its current branch by identity). */
static Outcome take(Hub *h, Db *db, const State *s, BranchVec *dead) {
    if (db->hub_seq == s->seq) return DONE;
    uint64_t uid = db->branches.items[db->cur_branch]->uid;
    if (db->hub_list != s->list_seq) take_list(db, s, uid);
    uid = db->branches.items[db->cur_branch]->uid;
    Branch *b = by_uid(s, uid);
    Outcome o = b ? load(h, b) : FAILED;
    if (o != DONE) return o;
    take_tables(db, b, dead);
    db->hub_seq = s->seq;
    db->all_ready = false;
    return DONE;
}

static void set_ready(Db *db) {
    size_t it = 0;
    const HmEntry *e;
    db->all_ready = true;
    while (db->all_ready && hm_next(&db->catalog.tables, &it, &e)) db->all_ready = store_table_ready(e->value);
}

static void unpin(Db *db) {
    if (db->pinned) pager_unpin(db->pager, db->pin_gen);
    db->pinned = false;
}

/* Takes durable (or head, for the writer) and makes sure that the pages
 * of tables whose rows are still in the file stay. */
static bool attach(Hub *h, Db *db, bool head) {
    BranchVec dead = {0};
    bool ok = false;
    pthread_mutex_lock(&h->mu);
    for (int tries = 0; tries < 1000; tries++) {
        if (!catch_up(h, &dead)) break;
        const State *s = head ? &h->head : &h->durable;
        bool same = db->hub_seq == s->seq;
        Outcome o = take(h, db, s, &dead);
        if (o == FAILED) break;
        if (o == AGAIN) continue;
        db->hub_epoch = h->epoch;
        db->view.gen = h->view.gen; /* (the root record is not needed) */
        db->view.page_count = h->view.page_count;
        if (!same || !db->all_ready) set_ready(db);
        if (db->all_ready || (db->pinned && db->pin_gen == h->view.gen)) {
            ok = true;
            break;
        }
        unpin(db);
        if (!pager_pin_gen(h->pager, h->view.gen)) break;
        db->pinned = true;
        db->pin_gen = h->view.gen;
        if (h->file_locked || !pager_newer(h->pager, h->view.gen)) {
            ok = true;
            break;
        }
    }
    pthread_mutex_unlock(&h->mu);
    free_dead(&dead);
    return ok;
}

/* ---- the writer ---- */

/* Waits for cv until end (µs, monotonic); false when it has passed. */
static bool wait_until(Hub *h, pthread_cond_t *cv, int64_t end) {
    int64_t left = end - now_us();
    if (left <= 0) return false;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    int64_t at = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000 + left;
    ts.tv_sec = (time_t)(at / 1000000);
    ts.tv_nsec = (long)(at % 1000000) * 1000;
    pthread_cond_timedwait(cv, &h->mu, &ts);
    return true;
}

/* Lock held: gives the file's lock back when nothing needs it. */
static void maybe_unlock_file(Hub *h) {
    if (!h->file_locked || h->writer || h->flushing || h->head.seq != h->durable.seq) return;
    pager_unlock(h->pager);
    h->file_locked = false;
    if (!h->draining) return;
    h->draining = false;
    h->not_before = now_us() + 2000; /* (waiting processes look every millisecond) */
    pthread_cond_broadcast(&h->writer_cv);
}

static void leave(Hub *h) {
    pthread_mutex_lock(&h->mu);
    h->writer = false;
    maybe_unlock_file(h);
    pthread_cond_signal(&h->writer_cv);
    pthread_mutex_unlock(&h->mu);
}

static bool enter(Hub *h) {
    int64_t end = now_us() + (int64_t)store_busy_timeout() * 1000;
    bool ok = true;
    pthread_mutex_lock(&h->mu);
    while (h->writer || h->draining) {
        if (!wait_until(h, &h->writer_cv, end)) {
            ok = false;
            break;
        }
    }
    if (ok) h->writer = true;
    bool need_file = ok && !h->file_locked;
    int64_t from = h->not_before;
    pthread_mutex_unlock(&h->mu);
    if (!need_file) return ok;
    int64_t now = now_us();
    if (from > now) {
        struct timespec ts = {0, (long)(from - now) * 1000};
        nanosleep(&ts, NULL);
        now = now_us();
    }
    ok = pager_lock(h->pager, end > now ? (int)((end - now) / 1000) : 0);
    BranchVec dead = {0};
    pthread_mutex_lock(&h->mu);
    if (ok) {
        ok = catch_up(h, &dead); /* (what others committed before we had the lock) */
        h->file_locked = true;
    }
    if (!ok) {
        h->writer = false;
        maybe_unlock_file(h);
        pthread_cond_signal(&h->writer_cv);
    }
    pthread_mutex_unlock(&h->mu);
    free_dead(&dead);
    return ok;
}

/* ---- writing to the file ---- */

/* Lock held, given up while the file is written; no other flush runs.
 * The state to write (h->head as it is now) becomes durable. extra: the
 * branch list to write instead (CREATE / DROP BRANCH; nothing else is new
 * then), dropped: the branch it leaves out. */
static bool flush(Hub *h, State *extra, Branch *dropped, BranchVec *dead) {
    h->flushing = true;
    State f = {0};
    f.seq = extra ? extra->seq : h->head.seq;
    f.list_seq = extra ? extra->list_seq : h->head.list_seq;
    f.next_uid = extra ? extra->next_uid : h->head.next_uid;
    f.n = extra ? extra->n : h->head.n;
    f.b = xcalloc(f.n + 1, sizeof *f.b);
    Branch **from = xcalloc(f.n + 1, sizeof *from); /* head's objects of the changed ones */
    bool *changed = xcalloc(f.n + 1, sizeof(bool));
    for (size_t i = 0; i < f.n; i++) {
        Branch *b = extra ? extra->b[i] : h->head.b[i];
        Branch *was = by_uid(&h->durable, b->uid);
        if (extra || b == was || !was) {
            f.b[i] = hold(b);
        } else { /* its record in the file is the durable object's */
            f.b[i] = with_record(b, was);
            from[i] = hold(b);
            changed[i] = true;
        }
    }
    PagerView v = {.gen = h->view.gen, .page_count = h->view.page_count};
    /* what the commit reads in objects that others use too is there
     * before the lock is given up */
    bool ok = !dropped || store_branch_trees(h->pager, &h->view, dropped);
    for (size_t i = 0; i < f.n && ok; i++) ok = store_branch_trees(h->pager, &h->view, f.b[i]);
    pthread_mutex_unlock(&h->mu);
    StoreCommit c = {.pager = h->pager, .view = &v, .branches = f.b, .n = f.n, .changed = extra ? NULL : changed,
                     .dropped = dropped, .next_uid = f.next_uid};
    ok = ok && store_write(&c);
    pthread_mutex_lock(&h->mu);
    if (ok) {
        /* in head, what was written is replaced by the object that knows
         * its place in the file */
        for (size_t i = 0; i < h->head.n && i < f.n && !extra; i++) {
            if (!changed[i] || h->head.b[i] != from[i]) continue;
            drop(h->head.b[i], dead);
            h->head.b[i] = hold(f.b[i]);
        }
        drop_list(&h->durable, dead);
        h->durable = f;
        pager_view_free(&h->view);
        h->view = v;
        if (extra) {
            drop_list(&h->head, dead);
            h->head = f;
            h->head.b = copy_list(&f, 0);
        }
    } else {
        for (size_t i = 0; i < f.n; i++) drop(f.b[i], dead);
        free(f.b);
        pager_view_free(&v);
        if (!extra) { /* every commit since durable is lost */
            h->epoch++;
            vec_push(&h->lost, h->durable.seq);
            drop_list(&h->head, dead);
            h->head = h->durable;
            h->head.b = copy_list(&h->durable, 0);
            h->head.seq = h->durable.seq = ++h->seq;
        }
    }
    for (size_t i = 0; i < f.n; i++) {
        if (from[i]) drop(from[i], dead);
    }
    free(from);
    free(changed);
    h->flushing = false;
    if (h->file_locked && pager_lock_wanted(h->pager)) h->draining = true;
    maybe_unlock_file(h);
    pthread_cond_broadcast(&h->flush_cv);
    return ok;
}

/* Lock held: waits until state seq is durable, writing it if nobody else
 * does. False if it was lost (epoch: h->epoch when it was made). */
static bool make_durable(Hub *h, uint64_t seq, uint64_t epoch, BranchVec *dead) {
    while (h->durable.seq < seq && h->epoch == epoch) {
        if (h->flushing) pthread_cond_wait(&h->flush_cv, &h->mu);
        else flush(h, NULL, NULL, dead);
    }
    return h->epoch == epoch || h->lost.items[epoch] >= seq;
}

/* ---- store.c's side ---- */

bool hub_begin(Db *db, bool write, uint32_t off, DbError *err) {
    Hub *h = db->hub;
    if (db->in_txn && db->snap_fixed) {
        if (!write || db->locked) return true;
        if (!enter(h)) return store_busy(off, err);
        pthread_mutex_lock(&h->mu);
        bool same = h->head.seq == db->hub_seq && h->epoch == db->hub_epoch;
        pthread_mutex_unlock(&h->mu);
        if (!same) {
            leave(h);
            return store_conflict(off, err);
        }
        db->locked = true;
        return true;
    }
    if (write && !db->locked) {
        if (!enter(h)) return store_busy(off, err);
        db->locked = true;
    }
    if (!attach(h, db, db->locked)) {
        db->load_failed = true;
        return db_error(err, "internal_error", off, "cannot read the database file: database file is corrupt");
    }
    if (db->in_txn) {
        db->snap_fixed = true;
        txn_resnap(db);
    }
    return true;
}

void hub_reset(Db *db) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    pthread_mutex_lock(&h->mu);
    if (db->hub_branch) drop(db->hub_branch, &dead);
    db->hub_branch = NULL;
    pthread_mutex_unlock(&h->mu);
    free_dead(&dead);
    db->hub_seq = 0;
}

void hub_implicit(Db *db) {
    DbError err = {0};
    Output scratch;
    out_init(&scratch, NULL, true);
    exec_txn(db, ST_BEGIN, 0, &scratch, &err);
    out_free(&scratch);
    db->implicit_txn = db->snap_fixed = true;
}

void hub_end(Db *db) {
    if (db->locked) leave(db->hub);
    db->locked = false;
}

bool hub_catalog(Db *db) { /* USE BRANCH: the list is up to date */
    Hub *h = db->hub;
    BranchVec dead = {0};
    pthread_mutex_lock(&h->mu);
    /* (take looks at the current branch again) */
    db->hub_seq = 0;
    if (db->hub_branch) drop(db->hub_branch, &dead);
    db->hub_branch = NULL;
    pthread_mutex_unlock(&h->mu);
    free_dead(&dead);
    for (size_t i = 0; i < db->branches.len; i++) { /* the tables of the one left */
        catalog_free(&db->branches.items[i]->cat);
        catalog_init(&db->branches.items[i]->cat);
    }
    return attach(h, db, false);
}

bool hub_commit(Db *db, DbError *err) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    bool ok = false;
    pthread_mutex_lock(&h->mu);
    if (h->epoch == db->hub_epoch) {
        uint64_t uid = db->branches.items[db->cur_branch]->uid;
        size_t i = 0;
        while (i < h->head.n && h->head.b[i]->uid != uid) i++;
        if (i < h->head.n) {
            store_name_tables(&db->catalog, &h->head.next_uid);
            Branch *b = shell(h->head.b[i]);
            share_tables(b, &db->catalog.tables, &db->vindexes);
            b->mem_gen = b->cat_gen;
            drop(h->head.b[i], &dead);
            h->head.b[i] = b;
            h->head.seq = ++h->seq;
            if (db->hub_branch) drop(db->hub_branch, &dead);
            db->hub_branch = hold(b);
            db->hub_seq = h->head.seq;
            /* the next writer goes on from here while we wait for the disk */
            h->writer = false;
            db->locked = false;
            pthread_cond_signal(&h->writer_cv);
            ok = make_durable(h, h->head.seq, db->hub_epoch, &dead);
        }
    }
    maybe_unlock_file(h);
    pthread_mutex_unlock(&h->mu);
    free_dead(&dead);
    db->dirty = false;
    if (ok) return true;
    db->hub_seq = 0;
    db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot write the database file");
    return false;
}

/* The writer's branch statements: all commits before them are written
 * first; then the new list is a commit of its own. */
static bool change_list(Db *db, State *s, Branch *dropped, BranchVec *dead) {
    Hub *h = db->hub;
    s->seq = s->list_seq = ++h->seq;
    bool ok = flush(h, s, dropped, dead);
    if (ok) {
        /* the session goes on from the new list; its tables (and what an
         * open transaction changed) are the same */
        uint64_t uid = db->branches.items[db->cur_branch]->uid;
        take_list(db, &h->durable, uid);
        db->hub_seq = h->durable.seq;
        if (db->hub_branch) drop(db->hub_branch, dead);
        db->hub_branch = hold(by_uid(&h->durable, uid));
        db->view.gen = h->view.gen;
        db->view.page_count = h->view.page_count;
    }
    drop_list(s, dead);
    return ok;
}

static bool settle(Hub *h, uint64_t epoch, BranchVec *dead) {
    bool ok = make_durable(h, h->head.seq, epoch, dead);
    while (h->flushing) pthread_cond_wait(&h->flush_cv, &h->mu);
    return ok;
}

bool hub_branch_create(Db *db, const char *name, const char *parent, DbError *err) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    pthread_mutex_lock(&h->mu);
    bool ok = settle(h, db->hub_epoch, &dead);
    if (ok) {
        State s = h->durable;
        s.b = copy_list(&h->durable, 1);
        size_t from = 0;
        while (from + 1 < s.n && ascii_casecmp_n(s.b[from]->name, strlen(s.b[from]->name), parent, strlen(parent)) != 0) from++;
        Branch *src = with_record(s.b[from], s.b[from]);
        src->mem_gen = s.b[from]->mem_gen;
        drop(s.b[from], &dead);
        s.b[from] = src;
        Branch *b = shell(src);
        free(b->name);
        free(b->parent);
        b->name = xstrndup(name, strlen(name));
        b->parent = xstrndup(src->name, strlen(src->name));
        b->uid = s.next_uid++;
        /* every page of the source is shared from here on */
        b->fork_gen = src->fork_gen = h->view.gen;
        s.b[s.n++] = b;
        ok = change_list(db, &s, NULL, &dead);
    }
    pthread_mutex_unlock(&h->mu);
    free_dead(&dead);
    return ok || db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot write the database file");
}

bool hub_branch_drop(Db *db, const char *name, DbError *err) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    pthread_mutex_lock(&h->mu);
    bool ok = settle(h, db->hub_epoch, &dead);
    if (ok) {
        State s = h->durable;
        s.b = copy_list(&h->durable, 0);
        size_t k = 0;
        while (k + 1 < s.n && ascii_casecmp_n(s.b[k]->name, strlen(s.b[k]->name), name, strlen(name)) != 0) k++;
        Branch *b = s.b[k];
        memmove(&s.b[k], &s.b[k + 1], sizeof *s.b * (s.n - k - 1));
        s.n--;
        ok = change_list(db, &s, b, &dead);
        drop(b, &dead);
    }
    pthread_mutex_unlock(&h->mu);
    free_dead(&dead);
    return ok || db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot write the database file");
}

bool hub_check_begin(Db *db) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    pthread_mutex_lock(&h->mu);
    bool ok = settle(h, db->hub_epoch, &dead);
    if (ok) {
        h->flushing = true;
        take_list(db, &h->durable, db->branches.items[db->cur_branch]->uid);
        db->view.gen = h->view.gen;
        db->view.page_count = h->view.page_count;
        db->view.root_len = h->view.root_len;
    }
    pthread_mutex_unlock(&h->mu);
    free_dead(&dead);
    return ok;
}

void hub_check_end(Db *db) {
    Hub *h = db->hub;
    db->view.root_len = 0;
    pthread_mutex_lock(&h->mu);
    h->flushing = false;
    pthread_cond_broadcast(&h->flush_cv);
    pthread_mutex_unlock(&h->mu);
}

/* ---- opening and sessions ---- */

/* Function pointers and settings that are chosen on first use: now, by
 * the only thread. */
static void choose_kernels(void) {
    threads_max();
    distance_method();
    vc_pick();
    ivf_pick();
}

Hub *hub_open(const char *path, char *errbuf, size_t errlen) {
    rows_threaded = true;
    choose_kernels();
    Hub *h = xcalloc(1, sizeof *h);
    pthread_mutex_init(&h->mu, NULL);
    pthread_cond_init(&h->writer_cv, NULL);
    pthread_cond_init(&h->flush_cv, NULL);
    h->path = xstrndup(path, strlen(path));
    h->pager = pager_open(path, errbuf, errlen);
    BranchVec dead = {0};
    bool ok = h->pager && catch_up(h, &dead);
    free_dead(&dead);
    if (ok) return h;
    if (h->pager) snprintf(errbuf, errlen, "database file is corrupt");
    hub_close(h);
    return NULL;
}

void hub_close(Hub *h) {
    if (!h) return;
    BranchVec dead = {0};
    drop_list(&h->durable, &dead);
    drop_list(&h->head, &dead);
    free_dead(&dead);
    pager_view_free(&h->view);
    vec_free(&h->lost);
    if (h->pager) pager_close(h->pager);
    pthread_mutex_destroy(&h->mu);
    pthread_cond_destroy(&h->writer_cv);
    pthread_cond_destroy(&h->flush_cv);
    free(h->path);
    free(h);
}

Db *hub_session(Hub *h) {
    char none[1];
    Db *db = db_open(NULL, none, sizeof none);
    if (!db) return NULL;
    db->path = xstrndup(h->path, strlen(h->path));
    db->pager = h->pager;
    db->hub = h;
    db->branches.items[0]->uid = 1; /* main */
    Session *s = xcalloc(1, sizeof *s);
    s->db = db;
    s->last_us = now_us();
    snprintf(s->branch, sizeof s->branch, "main");
    pthread_mutex_lock(&h->mu);
    s->id = ++h->last_id;
    s->next = h->sessions;
    h->sessions = s;
    pthread_mutex_unlock(&h->mu);
    db->session = s;
    return db;
}

void hub_session_close(Db *db) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    if (db->in_txn) txn_end(db, false);
    hub_end(db);
    unpin(db);
    pthread_mutex_lock(&h->mu);
    Session **p = &h->sessions;
    while (*p && (*p)->db != db) p = &(*p)->next;
    Session *s = *p;
    if (s) *p = s->next;
    if (db->hub_branch) drop(db->hub_branch, &dead);
    db->hub_branch = NULL;
    pthread_mutex_unlock(&h->mu);
    free(s);
    free_dead(&dead);
    db_close(db);
}

void hub_statement(Db *db, bool begins) {
    Hub *h = db->hub;
    Session *s = db->session;
    const char *branch = branch_current(db);
    if (strcmp(s->branch, branch) != 0) {
        pthread_mutex_lock(&h->mu);
        snprintf(s->branch, sizeof s->branch, "%s", branch);
        pthread_mutex_unlock(&h->mu);
    }
    if (begins) __atomic_add_fetch(&s->statements, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s->in_txn, db->in_txn && !db->implicit_txn, __ATOMIC_RELAXED);
    __atomic_store_n(&s->last_us, begins ? 0 : now_us(), __ATOMIC_RELAXED);
}

Table *hub_sessions_table(Db *db) {
    Table *t = table_new("minidb_sessions");
    table_add_column(t, "id", "INTEGER");
    table_add_column(t, "branch", "TEXT");
    table_add_column(t, "in_transaction", "INTEGER");
    table_add_column(t, "statements", "INTEGER");
    table_add_column(t, "idle_ms", "INTEGER");
    Hub *h = db->hub;
    if (!h) return t;
    int64_t now = now_us();
    pthread_mutex_lock(&h->mu);
    VEC(const Session *) v = {0};
    for (const Session *s = h->sessions; s; s = s->next) vec_push(&v, s);
    for (size_t i = v.len; i-- > 0;) { /* (the newest is first in the list) */
        const Session *s = v.items[i];
        int64_t last = __atomic_load_n(&s->last_us, __ATOMIC_RELAXED);
        Value vals[5] = {v_int(s->id), v_text(s->branch, (uint32_t)strlen(s->branch)),
                         v_int(__atomic_load_n(&s->in_txn, __ATOMIC_RELAXED) != 0),
                         v_int(__atomic_load_n(&s->statements, __ATOMIC_RELAXED)),
                         v_int(last && now > last ? (now - last) / 1000 : 0)};
        table_insert(t, vals);
    }
    pthread_mutex_unlock(&h->mu);
    vec_free(&v);
    return t;
}
