/* What the parts of the hub share: hub.c (states, sessions) and
 * hub_commit.c (the writer, writing to the file). Everything with a Hub
 * needs its lock (hub_lock) unless it says otherwise. */
#ifndef MINIDB_HUB_INT_H
#define MINIDB_HUB_INT_H

#include "hub.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>

#include "exec_int.h"
#include "pager.h"
#include "strbuf.h"
#include "util.h"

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
    /* its commit whose answer waits (hub_answer) */
    struct Session *next_reply;
    int reply;          /* Reply (atomic) */
    uint64_t seq, epoch; /* the commit's state */
    StrBuf answer;      /* handed over: to be sent to fd, */
    size_t answer_from; /* if the commit is lost, an error from here on */
    int fd;             /* −1: not yet handed over */
    int line, col;      /* where the statement begins (for the error) */
    bool lost;
} Session;

typedef enum {
    REPLY_NONE,
    REPLY_WAITS,  /* the commit is not durable, or the answer is on its way */
    REPLY_DONE,   /* durable, and the answer sent if it was handed over */
    REPLY_LOST    /* the same for a commit that was lost */
} Reply;

/* A session waiting for its turn (each has its own condition, so that
 * only the one that can go on is woken). Waiters are kept for reuse until
 * the hub is closed: one may be signalled after it has gone on. */
typedef struct Waiter {
    struct Waiter *next;
    pthread_cond_t cv;
    uint64_t seq; /* waiting for this state to be durable */
    bool go;
} Waiter;

enum { SIGNALS = 16 };

typedef struct Queue {
    Waiter *first, *last;
} Queue;

struct Hub {
    char *path;
    Pager *pager;
    pthread_mutex_t mu; /* everything below */
    Queue writers;      /* want to be the writer, in order */
    Queue flushers;     /* wait for a commit being written, or to write theirs */
    Waiter *spare;
    Waiter *signal[SIGNALS]; /* woken; signalled by unlock */
    int nsignal;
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
    Session *replies, **last_reply; /* commits whose answers wait, in order */
    bool busy;          /* the hub's thread writes: nobody else begins to */
    bool started, closing;
    pthread_t thread;
    pthread_cond_t work;    /* for the hub's thread */
    pthread_cond_t replied; /* for sessions that wait for their answer to be sent, */
    int sleepers;           /* so many */
};

int64_t hub_now_us(void); /* monotonic */
void hub_lock(Hub *h);
void hub_unlock(Hub *h);
/* Before sleeping in another way than hub_wait_in: the woken are signalled. */
void hub_signal_now(Hub *h);
/* Waits in q until woken (true) or until end (µs, monotonic; < 0: for
 * ever). */
bool hub_wait_in(Hub *h, Queue *q, uint64_t seq, int64_t end);
/* Takes the first waiter out of the queue and lets it go on. */
bool hub_wake_first(Hub *h, Queue *q);

/* Branch objects: shared, counted; dropped ones are freed by
 * hub_free_dead after the lock is given up. */
Branch *hub_hold(Branch *b);
void hub_drop(Branch *b, BranchVec *dead);
void hub_free_dead(BranchVec *dead);
void hub_drop_list(State *s, BranchVec *dead);
Branch **hub_copy_list(const State *s, size_t room);
Branch *hub_by_uid(const State *s, uint64_t uid);
Branch *hub_shell(const Branch *b);
Branch *hub_with_record(const Branch *b, const Branch *f);
void hub_share_tables(Branch *c, const HashMap *tables, const HashMap *vindexes);
/* Both states as other processes' commits have left the file. */
bool hub_catch_up(Hub *h, BranchVec *dead);
/* The session's list of branches (without tables) as state s has it. */
void hub_take_list(Db *db, const State *s, uint64_t cur_uid);

/* Ends the hub's thread (hub_close; no lock). */
void hub_stop(Hub *h);

/* The writer: one session at a time (they take and give up the lock
 * themselves). */
bool hub_enter(Hub *h);
void hub_leave(Hub *h);

#endif
