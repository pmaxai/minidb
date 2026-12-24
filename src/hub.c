/* The server's shared state: see hub.h. hub_commit.c has the writer and
 * its commits. */
#include "hub_int.h"

#include "distance.h"
#include "ivf_int.h"
#include "store.h"
#include "store_write.h"
#include "temp.h"
#include "threads.h"
#include "vcache_int.h"

#include <stdio.h>
#include <string.h>
#include <time.h>

int64_t hub_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

/* The lock is held for a microsecond or so: a short spin mostly saves the
 * two context switches of sleeping on it. */
void hub_lock(Hub *h) {
    for (int i = 0; i < 200; i++) {
        if (pthread_mutex_trylock(&h->mu) == 0) return;
#if defined(__x86_64__) || defined(__i386__)
        __builtin_ia32_pause();
#elif defined(__aarch64__)
        __asm__ __volatile__("yield");
#endif
    }
    pthread_mutex_lock(&h->mu);
}

/* (The woken are signalled after the lock is free: they need it.) */
void hub_unlock(Hub *h) {
    Waiter *sig[SIGNALS];
    int n = h->nsignal;
    memcpy(sig, h->signal, sizeof *sig * (size_t)n);
    h->nsignal = 0;
    pthread_mutex_unlock(&h->mu);
    for (int i = 0; i < n; i++) pthread_cond_signal(&sig[i]->cv);
}

/* Before sleeping, which gives the lock up. */
void hub_signal_now(Hub *h) {
    for (int i = 0; i < h->nsignal; i++) pthread_cond_signal(&h->signal[i]->cv);
    h->nsignal = 0;
}

/* ---- waiting ---- */

/* Waits in q until woken (true) or until end (µs, monotonic; < 0: for
 * ever). Lock held. */
bool hub_wait_in(Hub *h, Queue *q, uint64_t seq, int64_t end) {
    Waiter *w = h->spare;
    if (w) {
        h->spare = w->next;
    } else {
        w = xcalloc(1, sizeof *w);
        pthread_cond_init(&w->cv, NULL);
    }
    w->next = NULL;
    w->seq = seq;
    w->go = false;
    if (q->last) q->last->next = w;
    else q->first = w;
    q->last = w;
    hub_signal_now(h);
    while (!w->go) {
        if (end < 0) {
            pthread_cond_wait(&w->cv, &h->mu);
            continue;
        }
        int64_t left = end - hub_now_us();
        if (left <= 0) break;
        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        int64_t at = (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000 + left;
        ts.tv_sec = (time_t)(at / 1000000);
        ts.tv_nsec = (long)(at % 1000000) * 1000;
        pthread_cond_timedwait(&w->cv, &h->mu, &ts);
    }
    bool go = w->go;
    if (!go) { /* timed out: still in the queue */
        Waiter *before = NULL, *x = q->first;
        while (x != w) before = x, x = x->next;
        if (before) before->next = w->next;
        else q->first = w->next;
        if (q->last == w) q->last = before;
    }
    w->next = h->spare;
    h->spare = w;
    return go;
}

/* Takes the first waiter out of the queue and lets it go on. */
bool hub_wake_first(Hub *h, Queue *q) {
    Waiter *w = q->first;
    if (!w) return false;
    q->first = w->next;
    if (!q->first) q->last = NULL;
    w->go = true;
    if (h->nsignal == SIGNALS) hub_signal_now(h);
    h->signal[h->nsignal++] = w;
    return true;
}

/* ---- branch objects ---- */

Branch *hub_hold(Branch *b) {
    b->refs++;
    return b;
}

/* Lets go of a branch object; it is freed by free_dead after the lock
 * (freeing a big table takes a while). */
void hub_drop(Branch *b, BranchVec *dead) {
    if (--b->refs == 0) {
        b->refs = 1;
        vec_push(dead, b);
    }
}

void hub_free_dead(BranchVec *dead) {
    for (size_t i = 0; i < dead->len; i++) branch_free(dead->items[i]);
    vec_free(dead);
}

void hub_drop_list(State *s, BranchVec *dead) {
    for (size_t i = 0; i < s->n; i++) hub_drop(s->b[i], dead);
    free(s->b);
    s->b = NULL;
    s->n = 0;
}

Branch **hub_copy_list(const State *s, size_t room) {
    Branch **l = xcalloc(s->n + room + 1, sizeof *l);
    for (size_t i = 0; i < s->n; i++) l[i] = hub_hold(s->b[i]);
    return l;
}

Branch *hub_by_uid(const State *s, uint64_t uid) {
    for (size_t i = 0; i < s->n; i++) {
        if (s->b[i]->uid == uid) return s->b[i];
    }
    return NULL;
}

/* A new object for a branch: name and identity of b, no tables. */
Branch *hub_shell(const Branch *b) {
    Branch *c = branch_new(b->name, b->parent);
    c->uid = b->uid;
    c->fork_gen = b->fork_gen;
    c->cat_root = b->cat_root;
    c->cat_gen = b->cat_gen;
    c->cat_len = b->cat_len;
    c->mem_gen = NO_CATALOG;
    return c;
}

/* c gets references to the tables in from, and the vector indexes (but not
 * what is a session's own: TEMP tables). */
void hub_share_tables(Branch *c, const HashMap *tables, const HashMap *vindexes) {
    size_t it = 0;
    const HmEntry *e;
    while (hm_next(tables, &it, &e)) {
        if (!((const Table *)e->value)->temp) catalog_put(&c->cat, table_ref(e->value));
    }
    hm_free(&c->vindexes);
    vindex_map_copy_stored(&c->vindexes, vindexes);
}

/* A copy of b with other file pages (page = where its catalog record is,
 * from f) and its own list of tables. */
Branch *hub_with_record(const Branch *b, const Branch *f) {
    Branch *c = hub_shell(f);
    hub_share_tables(c, &b->cat.tables, &b->vindexes);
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
        const Branch *was = hub_by_uid(&h->durable, s.b[i]->uid);
        if (!was || was->mem_gen == NO_CATALOG) continue;
        hub_share_tables(s.b[i], &was->cat.tables, &was->vindexes);
        s.b[i]->mem_gen = was->mem_gen;
    }
    s.seq = s.list_seq = ++h->seq;
    hub_drop_list(&h->durable, dead);
    hub_drop_list(&h->head, dead);
    h->durable = s;
    h->head = s;
    h->head.b = hub_copy_list(&s, 0);
    return true;
}

/* Brings the states up to other processes' commits. Without the file lock
 * more may follow at any moment. */
bool hub_catch_up(Hub *h, BranchVec *dead) {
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
void hub_take_list(Db *db, const State *s, uint64_t cur_uid) {
    for (size_t i = 0; i < db->branches.len; i++) branch_free(db->branches.items[i]);
    db->branches.len = 0;
    db->cur_branch = 0;
    bool found = false;
    for (size_t i = 0; i < s->n; i++) {
        vec_push(&db->branches, hub_shell(s->b[i]));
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
            if (!t->temp && catalog_find(&b->cat, t->name) != t) vec_push(&gone, e->value);
        }
        for (size_t i = 0; i < gone.len; i++) {
            catalog_detach(&db->catalog, gone.items[i]->name);
            vec_push(&old, gone.items[i]);
        }
        vec_free(&gone);
    }
    HashMap vold = db->vindexes;
    vindex_map_copy(&db->vindexes, &b->vindexes);
    vindex_temps_move(&vold, &db->vindexes, &db->catalog);
    vindex_map_free(&vold);
    if (db->hub_branch) hub_drop(db->hub_branch, dead);
    db->hub_branch = hub_hold(b);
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
    if (db->hub_list != s->list_seq) hub_take_list(db, s, uid);
    uid = db->branches.items[db->cur_branch]->uid;
    Branch *b = hub_by_uid(s, uid);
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
    hub_lock(h);
    for (int tries = 0; tries < 1000; tries++) {
        if (!hub_catch_up(h, &dead)) break;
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
    hub_unlock(h);
    hub_free_dead(&dead);
    return ok;
}

/* ---- store.c's side ---- */

bool hub_begin(Db *db, bool write, uint32_t off, DbError *err) {
    Hub *h = db->hub;
    if (db->in_txn && db->snap_fixed) {
        if (!write || db->locked) return true;
        if (!hub_enter(h)) return store_busy(off, err);
        hub_lock(h);
        bool same = h->head.seq == db->hub_seq && h->epoch == db->hub_epoch;
        hub_unlock(h);
        if (!same) {
            hub_leave(h);
            return store_conflict(off, err);
        }
        db->locked = true;
        return true;
    }
    if (write && !db->locked) {
        if (!hub_enter(h)) return store_busy(off, err);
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
    hub_lock(h);
    if (db->hub_branch) hub_drop(db->hub_branch, &dead);
    db->hub_branch = NULL;
    hub_unlock(h);
    hub_free_dead(&dead);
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
    if (db->locked) hub_leave(db->hub);
    db->locked = false;
}

bool hub_catalog(Db *db) { /* USE BRANCH: the list is up to date */
    Hub *h = db->hub;
    BranchVec dead = {0};
    hub_lock(h);
    /* (take looks at the current branch again) */
    db->hub_seq = 0;
    if (db->hub_branch) hub_drop(db->hub_branch, &dead);
    db->hub_branch = NULL;
    hub_unlock(h);
    hub_free_dead(&dead);
    for (size_t i = 0; i < db->branches.len; i++) { /* the tables of the one left */
        catalog_free(&db->branches.items[i]->cat);
        catalog_init(&db->branches.items[i]->cat);
    }
    return attach(h, db, false);
}

/* ---- opening and sessions ---- */

/* Function pointers and settings that are chosen on first use: now, by
 * the only thread. */
void hub_choose_kernels(void) {
    threads_max();
    distance_method();
    vc_pick();
    ivf_pick();
}

Hub *hub_open(const char *path, char *errbuf, size_t errlen) {
    rows_threaded = true;
    hub_choose_kernels();
    Hub *h = xcalloc(1, sizeof *h);
    pthread_mutex_init(&h->mu, NULL);
    pthread_cond_init(&h->work, NULL);
    pthread_cond_init(&h->replied, NULL);
    h->path = xstrndup(path, strlen(path));
    h->pager = pager_open(path, errbuf, errlen);
    BranchVec dead = {0};
    bool ok = h->pager && hub_catch_up(h, &dead);
    hub_free_dead(&dead);
    if (ok) return h;
    if (h->pager) snprintf(errbuf, errlen, "database file is corrupt");
    hub_close(h);
    return NULL;
}

void hub_close(Hub *h) {
    if (!h) return;
    hub_stop(h);
    BranchVec dead = {0};
    hub_drop_list(&h->durable, &dead);
    hub_drop_list(&h->head, &dead);
    hub_free_dead(&dead);
    pager_view_free(&h->view);
    vec_free(&h->lost);
    for (Waiter *w = h->spare, *next; w; w = next) {
        next = w->next;
        pthread_cond_destroy(&w->cv);
        free(w);
    }
    if (h->pager) pager_close(h->pager);
    pthread_cond_destroy(&h->work);
    pthread_cond_destroy(&h->replied);
    pthread_mutex_destroy(&h->mu);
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
    s->last_us = hub_now_us();
    snprintf(s->branch, sizeof s->branch, "main");
    sb_init(&s->answer);
    hub_lock(h);
    s->id = ++h->last_id;
    s->next = h->sessions;
    h->sessions = s;
    hub_unlock(h);
    db->session = s;
    return db;
}

void hub_session_close(Db *db) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    hub_settle(db);
    if (db->in_txn) txn_end(db, false);
    hub_end(db);
    unpin(db);
    hub_lock(h);
    Session **p = &h->sessions;
    while (*p && (*p)->db != db) p = &(*p)->next;
    Session *s = *p;
    if (s) *p = s->next;
    if (db->hub_branch) hub_drop(db->hub_branch, &dead);
    db->hub_branch = NULL;
    hub_unlock(h);
    if (s) sb_free(&s->answer);
    free(s);
    hub_free_dead(&dead);
    db_close(db);
}

void hub_statement(Db *db, bool begins) {
    Hub *h = db->hub;
    Session *s = db->session;
    const char *branch = branch_current(db);
    if (strcmp(s->branch, branch) != 0) {
        hub_lock(h);
        snprintf(s->branch, sizeof s->branch, "%s", branch);
        hub_unlock(h);
    }
    if (begins) __atomic_add_fetch(&s->statements, 1, __ATOMIC_RELAXED);
    __atomic_store_n(&s->in_txn, db->in_txn && !db->implicit_txn, __ATOMIC_RELAXED);
    __atomic_store_n(&s->last_us, begins ? 0 : hub_now_us(), __ATOMIC_RELAXED);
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
    int64_t now = hub_now_us();
    hub_lock(h);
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
    hub_unlock(h);
    vec_free(&v);
    return t;
}
