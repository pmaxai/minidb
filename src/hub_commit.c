/* The hub's writer and its commits: see hub.h. */
#include "hub_int.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

#include "output.h"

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

/* Lock held: the file is not being written any more. The sessions whose
 * state is durable (or lost) go on, those that only wait for this moment
 * (UINT64_MAX), and the first of the others, which writes the next state,
 * unless the hub's own thread does that: with answers waiting, it does
 * from now on. */
static void flush_over(Hub *h) {
    h->flushing = false;
    if (h->replies && !h->busy) {
        h->busy = true;
        pthread_cond_signal(&h->work);
    }
    Queue q = h->flushers;
    h->flushers = (Queue){0};
    bool next = h->busy;
    while (q.first) {
        Waiter *w = q.first;
        if (w->seq <= h->durable.seq || w->seq == UINT64_MAX || !next) {
            next = next || (w->seq > h->durable.seq && w->seq != UINT64_MAX);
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
    if (h->file_locked && pager_lock_wanted(h->pager)) h->draining = true;
    flush_over(h);
    maybe_unlock_file(h);
    return ok;
}

/* Commit seq, made when h->epoch was epoch, was never written. */
static bool is_lost(const Hub *h, uint64_t seq, uint64_t epoch) {
    return h->epoch != epoch && h->lost.items[epoch] < seq;
}

/* Lock held: waits until state seq is durable, writing it if nobody else
 * does. False if it was lost (epoch: h->epoch when it was made). */
static bool make_durable(Hub *h, uint64_t seq, uint64_t epoch, BranchVec *dead) {
    while (h->durable.seq < seq && h->epoch == epoch) {
        if (h->flushing || h->busy) hub_wait_in(h, &h->flushers, seq, -1);
        else flush(h, NULL, NULL, dead);
    }
    return !is_lost(h, seq, epoch);
}

/* ---- answers sent by the hub's thread (hub.h) ---- */

enum { ANSWER_MOST = 1 << 14 }; /* (longer ones the sessions send) */

/* The commit is lost, and with it what the answer says. */
static void answer_lost(const Session *s, StrBuf *out, size_t from) {
    out->len = from;
    DbError e = {0};
    db_error(&e, "internal_error", 0, "cannot write the database file");
    db_error_default_hint(&e);
    Output o;
    out_init_buf(&o, out);
    out_error(&o, &e, s->line, s->col);
    out_flush(&o);
    out_free(&o);
}

/* Sends the answer. False if the client does not take it now (block:
 * waits). */
static bool answer_send(Session *s, bool block) {
#ifdef MSG_NOSIGNAL
    const int flags = MSG_NOSIGNAL | (block ? 0 : MSG_DONTWAIT);
#else
    const int flags = block ? 0 : MSG_DONTWAIT;
#endif
    size_t off = 0;
    while (off < s->answer.len) {
        ssize_t w = send(s->fd, s->answer.buf + off, s->answer.len - off, flags);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0 && !block && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            memmove(s->answer.buf, s->answer.buf + off, s->answer.len - off);
            s->answer.len -= off;
            return false;
        }
        if (w <= 0) break; /* (gone: the session will see) */
        off += (size_t)w;
    }
    sb_clear(&s->answer);
    return true;
}

/* The session may go on, and even end: s is not touched afterwards. */
static void answer_done(Session *s, Reply r) { __atomic_store_n(&s->reply, r, __ATOMIC_RELEASE); }

static void wake_settlers(Hub *h) {
    if (h->sleepers) pthread_cond_broadcast(&h->replied);
}

/* A client that sends without reading what it gets: a thread waits for
 * it, not everybody. */
static void *slow_answer(void *arg) {
    Session *s = arg;
    Hub *h = s->db->hub;
    const Reply r = s->lost ? REPLY_LOST : REPLY_DONE;
    answer_send(s, true);
    hub_lock(h);
    answer_done(s, r);
    wake_settlers(h);
    hub_unlock(h);
    return NULL;
}

/* Lock held: the answers whose commits are durable or lost leave the
 * list; returned are those handed over (linked). */
static Session *take_replies(Hub *h) {
    Session *first = NULL, **last = &first, *s;
    while ((s = h->replies) != NULL && (h->epoch != s->epoch || h->durable.seq >= s->seq)) {
        h->replies = s->next_reply;
        if (!h->replies) h->last_reply = &h->replies;
        s->next_reply = NULL;
        s->lost = is_lost(h, s->seq, s->epoch);
        if (s->fd < 0) { /* the session has not come to that yet: it sends it */
            answer_done(s, s->lost ? REPLY_LOST : REPLY_DONE);
            wake_settlers(h);
            continue;
        }
        *last = s;
        last = &s->next_reply;
    }
    return first;
}

static void send_replies(Session *s) {
    for (Session *next; s; s = next) {
        next = s->next_reply;
        if (s->lost) answer_lost(s, &s->answer, s->answer_from);
        if (answer_send(s, false)) {
            answer_done(s, s->lost ? REPLY_LOST : REPLY_DONE);
            continue;
        }
        pthread_t t;
        if (pthread_create(&t, NULL, slow_answer, s) == 0) pthread_detach(t);
        else slow_answer(s);
    }
}

/* The hub's thread: from the moment on that answers wait, it writes what
 * has come, sends the answers, and again, until nothing is left. */
static void *write_on(void *arg) {
    Hub *h = arg;
    hub_lock(h);
    for (;;) {
        while (!h->busy && !h->closing) {
            hub_signal_now(h);
            pthread_cond_wait(&h->work, &h->mu);
        }
        if (!h->busy) break;
        BranchVec dead = {0};
        Session *ready = take_replies(h);
        if (!ready) {
            if (h->flushing) {
                hub_wait_in(h, &h->flushers, UINT64_MAX, -1);
            } else if (h->durable.seq < h->head.seq) {
                flush(h, NULL, NULL, &dead);
                ready = take_replies(h);
            } else {
                h->busy = false;
                maybe_unlock_file(h);
            }
        }
        if (!ready && !dead.len) continue;
        hub_unlock(h);
        send_replies(ready);
        hub_free_dead(&dead);
        hub_lock(h);
        wake_settlers(h);
    }
    hub_unlock(h);
    return NULL;
}

void hub_stop(Hub *h) {
    if (!h->started) return;
    hub_lock(h);
    h->closing = true;
    pthread_cond_signal(&h->work);
    hub_unlock(h);
    pthread_join(h->thread, NULL);
    h->started = false;
}

/* Lock held: the session's commit (the newest state) is going to be
 * written by the hub's thread, which will also send the answer. */
static bool defer_answer(Hub *h, Db *db) {
    if (!db->may_defer || (!h->flushing && !h->busy)) return false;
    if (!h->started) {
        if (pthread_create(&h->thread, NULL, write_on, h) != 0) return false;
        h->started = true;
    }
    Session *s = db->session;
    s->seq = h->head.seq;
    s->epoch = db->hub_epoch;
    s->fd = -1;
    s->next_reply = NULL;
    s->reply = REPLY_WAITS;
    if (!h->replies) h->last_reply = &h->replies;
    *h->last_reply = s;
    h->last_reply = &s->next_reply;
    db->deferred = true;
    return true; /* (busy, or flush_over will wake the thread) */
}

/* Lock held or not needed: the answer has been sent, or the session may
 * send it. */
static Reply reply_wait(Db *db) {
    Hub *h = db->hub;
    Session *s = db->session;
    for (int i = 0; i < 100; i++) {
        const int r = __atomic_load_n(&s->reply, __ATOMIC_ACQUIRE);
        if (r != REPLY_WAITS) return r;
    }
    hub_lock(h);
    h->sleepers++;
    while (__atomic_load_n(&s->reply, __ATOMIC_ACQUIRE) == REPLY_WAITS) pthread_cond_wait(&h->replied, &h->mu);
    h->sleepers--;
    hub_unlock(h);
    return s->reply;
}

bool hub_answer(Db *db, int fd, StrBuf *out, size_t from) {
    if (!db->deferred) return false;
    Hub *h = db->hub;
    Session *s = db->session;
    s->line = db->answer_line;
    s->col = db->answer_col;
    bool taken = false;
    hub_lock(h);
    if (s->reply == REPLY_WAITS && out->len <= ANSWER_MOST) {
        const StrBuf empty = s->answer;
        s->answer = *out;
        *out = empty;
        s->answer_from = from;
        s->fd = fd;
        taken = true;
    }
    hub_unlock(h);
    if (!taken && reply_wait(db) == REPLY_LOST) answer_lost(s, out, from);
    return taken;
}

void hub_settle(Db *db) {
    if (!db->deferred) return;
    const Reply r = reply_wait(db);
    db->deferred = false;
    db->session->reply = REPLY_NONE;
    if (r != REPLY_LOST) return;
    db->hub_seq = 0;
    store_reset(db); /* the rows in memory are not what the file has */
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
            ok = defer_answer(h, db) || make_durable(h, h->head.seq, db->hub_epoch, &dead);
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
    flush_over(h);
    hub_unlock(h);
}
