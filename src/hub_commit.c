/* The hub's writer and its commits: see hub.h. */
#include "hub_int.h"

#include <string.h>
#include <time.h>

#include "store.h"
#include "store_write.h"

/* ---- the writer ---- */

/* Lock held: gives the file's lock back when nothing needs it. */
static void maybe_unlock_file(Hub *h) {
    if (!h->file_locked || h->writer || h->flushing || h->head.seq != h->durable.seq) return;
    pager_unlock(h->pager);
    h->file_locked = false;
    if (!h->draining) return;
    h->draining = false;
    h->not_before = hub_now_us() + 2000; /* (waiting processes look every millisecond) */
    h->writer = hub_wake_first(h, &h->writers);
}

/* Lock held: the writer has finished; the next one in the queue is the
 * writer now. */
static void pass_on(Hub *h) {
    h->writer = !h->draining && hub_wake_first(h, &h->writers);
    maybe_unlock_file(h);
}

void hub_leave(Hub *h) {
    hub_lock(h);
    pass_on(h);
    hub_unlock(h);
}

bool hub_enter(Hub *h) {
    int64_t end = hub_now_us() + (int64_t)store_busy_timeout() * 1000;
    hub_lock(h);
    bool ok = (!h->writer && !h->draining) || hub_wait_in(h, &h->writers, 0, end);
    if (ok) h->writer = true;
    bool need_file = ok && !h->file_locked;
    int64_t from = h->not_before;
    hub_unlock(h);
    if (!need_file) return ok;
    int64_t now = hub_now_us();
    if (from > now) {
        struct timespec ts = {0, (long)(from - now) * 1000};
        nanosleep(&ts, NULL);
        now = hub_now_us();
    }
    ok = pager_lock(h->pager, end > now ? (int)((end - now) / 1000) : 0);
    BranchVec dead = {0};
    hub_lock(h);
    if (ok) {
        ok = hub_catch_up(h, &dead); /* (what others committed before we had the lock) */
        h->file_locked = true;
    }
    if (!ok) pass_on(h);
    hub_unlock(h);
    hub_free_dead(&dead);
    return ok;
}

/* ---- writing to the file ---- */

/* After a flush: the sessions whose state is durable (or lost) go on, and
 * the first of the others, which writes the next one. */
static void wake_flushers(Hub *h) {
    Queue q = h->flushers;
    h->flushers = (Queue){0};
    bool next = false;
    while (q.first) {
        Waiter *w = q.first;
        if (w->seq <= h->durable.seq || !next) {
            next = next || w->seq > h->durable.seq;
            hub_wake_first(h, &q);
            continue;
        }
        q.first = w->next;
        w->next = NULL;
        if (h->flushers.last) h->flushers.last->next = w;
        else h->flushers.first = w;
        h->flushers.last = w;
    }
}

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
        Branch *was = hub_by_uid(&h->durable, b->uid);
        if (extra || b == was || !was) {
            f.b[i] = hub_hold(b);
        } else { /* its record in the file is the durable object's */
            f.b[i] = hub_with_record(b, was);
            from[i] = hub_hold(b);
            changed[i] = true;
        }
    }
    PagerView v = {.gen = h->view.gen, .page_count = h->view.page_count};
    /* what the commit reads in objects that others use too is there
     * before the lock is given up */
    bool ok = !dropped || store_branch_trees(h->pager, &h->view, dropped);
    for (size_t i = 0; i < f.n && ok; i++) ok = store_branch_trees(h->pager, &h->view, f.b[i]);
    hub_unlock(h);
    StoreCommit c = {.pager = h->pager, .view = &v, .branches = f.b, .n = f.n, .changed = extra ? NULL : changed,
                     .dropped = dropped, .next_uid = f.next_uid};
    ok = ok && store_write(&c);
    hub_lock(h);
    if (ok) {
        /* in head, what was written is replaced by the object that knows
         * its place in the file */
        for (size_t i = 0; i < h->head.n && i < f.n && !extra; i++) {
            if (!changed[i] || h->head.b[i] != from[i]) continue;
            hub_drop(h->head.b[i], dead);
            h->head.b[i] = hub_hold(f.b[i]);
        }
        hub_drop_list(&h->durable, dead);
        h->durable = f;
        pager_view_free(&h->view);
        h->view = v;
        if (extra) {
            hub_drop_list(&h->head, dead);
            h->head = f;
            h->head.b = hub_copy_list(&f, 0);
        }
    } else {
        for (size_t i = 0; i < f.n; i++) hub_drop(f.b[i], dead);
        free(f.b);
        pager_view_free(&v);
        if (!extra) { /* every commit since durable is lost */
            h->epoch++;
            vec_push(&h->lost, h->durable.seq);
            hub_drop_list(&h->head, dead);
            h->head = h->durable;
            h->head.b = hub_copy_list(&h->durable, 0);
            h->head.seq = h->durable.seq = ++h->seq;
        }
    }
    for (size_t i = 0; i < f.n; i++) {
        if (from[i]) hub_drop(from[i], dead);
    }
    free(from);
    free(changed);
    h->flushing = false;
    if (h->file_locked && pager_lock_wanted(h->pager)) h->draining = true;
    maybe_unlock_file(h);
    wake_flushers(h);
    return ok;
}

/* Lock held: waits until state seq is durable, writing it if nobody else
 * does. False if it was lost (epoch: h->epoch when it was made). */
static bool make_durable(Hub *h, uint64_t seq, uint64_t epoch, BranchVec *dead) {
    while (h->durable.seq < seq && h->epoch == epoch) {
        if (h->flushing) hub_wait_in(h, &h->flushers, seq, -1);
        else flush(h, NULL, NULL, dead);
    }
    return h->epoch == epoch || h->lost.items[epoch] >= seq;
}

/* ---- commits ---- */

bool hub_commit(Db *db, DbError *err) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    bool ok = false;
    hub_lock(h);
    if (h->epoch == db->hub_epoch) {
        uint64_t uid = db->branches.items[db->cur_branch]->uid;
        size_t i = 0;
        while (i < h->head.n && h->head.b[i]->uid != uid) i++;
        if (i < h->head.n) {
            store_name_tables(&db->catalog, &h->head.next_uid);
            Branch *b = hub_shell(h->head.b[i]);
            hub_share_tables(b, &db->catalog.tables, &db->vindexes);
            b->mem_gen = b->cat_gen;
            hub_drop(h->head.b[i], &dead);
            h->head.b[i] = b;
            h->head.seq = ++h->seq;
            if (db->hub_branch) hub_drop(db->hub_branch, &dead);
            db->hub_branch = hub_hold(b);
            db->hub_seq = h->head.seq;
            /* the next writer goes on from here while we wait for the disk */
            pass_on(h);
            db->locked = false;
            ok = make_durable(h, h->head.seq, db->hub_epoch, &dead);
        }
    }
    maybe_unlock_file(h);
    hub_unlock(h);
    hub_free_dead(&dead);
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
        hub_take_list(db, &h->durable, uid);
        db->hub_seq = h->durable.seq;
        if (db->hub_branch) hub_drop(db->hub_branch, dead);
        db->hub_branch = hub_hold(hub_by_uid(&h->durable, uid));
        db->view.gen = h->view.gen;
        db->view.page_count = h->view.page_count;
    }
    hub_drop_list(s, dead);
    return ok;
}

static bool settle(Hub *h, uint64_t epoch, BranchVec *dead) {
    bool ok = make_durable(h, h->head.seq, epoch, dead);
    while (h->flushing) hub_wait_in(h, &h->flushers, UINT64_MAX, -1);
    return ok;
}

bool hub_branch_create(Db *db, const char *name, const char *parent, DbError *err) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    hub_lock(h);
    bool ok = settle(h, db->hub_epoch, &dead);
    if (ok) {
        State s = h->durable;
        s.b = hub_copy_list(&h->durable, 1);
        size_t from = 0;
        while (from + 1 < s.n && ascii_casecmp_n(s.b[from]->name, strlen(s.b[from]->name), parent, strlen(parent)) != 0) from++;
        Branch *src = hub_with_record(s.b[from], s.b[from]);
        src->mem_gen = s.b[from]->mem_gen;
        hub_drop(s.b[from], &dead);
        s.b[from] = src;
        Branch *b = hub_shell(src);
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
    hub_unlock(h);
    hub_free_dead(&dead);
    return ok || db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot write the database file");
}

bool hub_branch_drop(Db *db, const char *name, DbError *err) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    hub_lock(h);
    bool ok = settle(h, db->hub_epoch, &dead);
    if (ok) {
        State s = h->durable;
        s.b = hub_copy_list(&h->durable, 0);
        size_t k = 0;
        while (k + 1 < s.n && ascii_casecmp_n(s.b[k]->name, strlen(s.b[k]->name), name, strlen(name)) != 0) k++;
        Branch *b = s.b[k];
        memmove(&s.b[k], &s.b[k + 1], sizeof *s.b * (s.n - k - 1));
        s.n--;
        ok = change_list(db, &s, b, &dead);
        hub_drop(b, &dead);
    }
    hub_unlock(h);
    hub_free_dead(&dead);
    return ok || db_error(err, "internal_error", ERR_AT_STATEMENT, "cannot write the database file");
}

bool hub_check_begin(Db *db) {
    Hub *h = db->hub;
    BranchVec dead = {0};
    hub_lock(h);
    bool ok = settle(h, db->hub_epoch, &dead);
    if (ok) {
        h->flushing = true;
        hub_take_list(db, &h->durable, db->branches.items[db->cur_branch]->uid);
        db->view.gen = h->view.gen;
        db->view.page_count = h->view.page_count;
        db->view.root_len = h->view.root_len;
    }
    hub_unlock(h);
    hub_free_dead(&dead);
    return ok;
}

void hub_check_end(Db *db) {
    Hub *h = db->hub;
    db->view.root_len = 0;
    hub_lock(h);
    h->flushing = false;
    wake_flushers(h);
    hub_unlock(h);
}
