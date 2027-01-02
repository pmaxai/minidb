/* Waiting SELECTs on several sessions at once: see pipeline.h. */
#include "pipeline.h"

#include "bert_pool.h"
#include "catalog.h"
#include "embed.h"
#include "embed_ahead.h"
#include "hub.h"
#include "methods.h"
#include "pragma.h"
#include "strbuf.h"
#include "threads.h"
#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#ifdef __linux__
#include <sched.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

enum {
    WINDOW_LEAST = 32, /* statements handed out and not answered, at most: this, */
    WINDOW_EACH = 8,   /* or so many for each worker */
    LIGHT_AFTER = 16,  /* a run is judged after this many statements */
    PROBE_FIRST = 12,  /* the first statements of a run are asked what they waited for, */
    PROBE = 8,         /* later one in so many, */
    PROBES = 8,        /* and after this many answers the run is judged by them */
    SAMPLE = 4,        /* the main loop times one candidate in so many */
    BATCH = 64,        /* method batched: answers that wait to be written together, at most, */
    BATCH_US = 4000,   /* for how long (looked at when a statement ends), */
    BATCH_LEAST = 4,   /* and at least so many if they come in time: */
    BATCH_STEP_NS = 4000, /* one more for every so much time a statement of the run takes */
    APART_MOST = 15,   /* method apart of worker_wake: so many sleeping threads are sent to cores of their own */
};
#define STACK_BYTES ((size_t)16 << 20) /* (as the server's sessions) */
/* Answers that wait for an earlier one: when they hold more than this, no
 * further statement is begun until the earlier one is printed (a long
 * answer is kept by every statement that finished behind a slow one). */
#define HELD_BYTES ((size_t)64 << 20)
/* Method batched: answers in order that wait to be written while a thread
 * writes the ones before; with more than this the next thread waits for it. */
#define PEND_BYTES ((size_t)4 << 20)

typedef enum { J_FREE, J_QUEUED, J_RUNNING, J_DONE, J_BACK } JobState;

typedef struct Job {
    StrBuf text; /* the statement (a copy: the reader's buffer moves) */
    int line, col;
    StrBuf out;  /* its answer */
    JobState state;
} Job;

typedef struct Worker {
    Pipeline *p;
    pthread_t th;
    Db *db;
    bool asleep; /* waits for a job (under the lock) */
    bool sent;   /* area worker_wake, method apart: it is to wake on one core, and takes all of them back when it runs */
} Worker;

struct Pipeline {
    Db *db;
    Output *out;
    int nworkers;         /* threads besides the main one, which runs statements too */
    Worker *w;
    Db *own;              /* the main thread's reader session */
    bool started, failed; /* threads were asked for; they could not be had */
    int wake[2];          /* a byte for the main thread waiting in poll */
    pthread_mutex_t mu;   /* everything below */
    pthread_cond_t work;  /* for the workers: jobs, or quit */
    Job *jobs;            /* job k is jobs[k % window] */
    uint64_t window;
    uint64_t head;        /* the first job not printed, */
    uint64_t next;        /* the first no worker has taken, */
    uint64_t tail;        /* one past the last handed out */
    int running;
    size_t held_bytes;    /* answers ready and not printed */
    /* method batched: answers printed into the output's buffer and not
     * handed to the system yet, and since when the first of them waits */
    bool embeds;          /* area embed_queries, method together: embed() calls of handed-out statements are noted */
    bool batches;
    StrBuf pend, sending; /* the answers that wait, and those a thread is writing */
    bool writing;         /* a thread writes (without the lock) */
    int sendwait;         /* threads waiting for it to be done, */
    pthread_cond_t sent;  /* told here */
    uint64_t unsent, batch_most; /* answers in pend; at most so many */
    int64_t unsent_at, batch_ns; /* since when the first waits; at most so long */
    uint64_t n_sent, n_writes;   /* (trace) */
    int sleepers;         /* workers waiting for jobs */
    bool apart;           /* area worker_wake, methods apart and early (wake_apart) */
    bool early;           /* … method early (pipeline_look) */
    bool paused;          /* … the main thread has waited for input since the last run began */
#ifdef __linux__
    cpu_set_t cores;      /* … the cores the main thread may use, as of the last wake_apart */
#endif
    bool active;          /* a run: workers take jobs */
    bool back;            /* a job was given back: no more are taken; */
    bool loads;           /* … the main session is to read a table for it */
    bool quit;
    bool waits;           /* the main thread waits … */
    uint64_t until;       /* … for head to reach this (or for a job given back, with none running) */
    double recall;        /* the main session's PRAGMA vector_recall */
    int64_t run_ns;       /* this run: time in statements, */
    uint64_t run_jobs;    /* and how many; */
    int64_t probe_cpu;    /* of the statements asked: the processor time their threads had, */
    int64_t probe_wall;   /* of this much time; */
    int probes, slept;    /* how many of them, and how many went to sleep on the way */
    /* the main thread's own: */
    int64_t min_ns;       /* a run pays from statements this long */
    int64_t avg_ns;       /* recent candidates */
    int64_t attach_ns;    /* what giving the readers the tables took last time */
    unsigned sample;
    uint64_t skip;        /* candidates to leave alone before the next run, */
    uint64_t backoff;     /* after the last one ended with a job given back, */
    uint64_t load_skip;   /* … for a table */
    uint64_t n_runs, n_jobs, n_back, n_held; /* MINIDB_STATEMENTS_TRACE=1: printed at the end */
    uint64_t run_own, n_own, first_own, first_jobs; /* … statements the main thread ran itself: this run, all, the first run (of so many) */
};

int64_t pipeline_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* The processor time this thread has had. */
static int64_t thread_cpu(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) return 0;
    return (int64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

/* How often this thread has gone to sleep by itself (waiting for a lock:
 * being pushed off the processor by others does not count); -1 where the
 * system does not say. */
static long thread_sleeps(void) {
#ifdef RUSAGE_THREAD
    struct rusage ru;
    if (getrusage(RUSAGE_THREAD, &ru) == 0) return ru.ru_nvcsw;
#endif
    return -1;
}

/* ---- which statements ---- */

static bool word(const char *s, size_t n, const char *w, size_t wn) {
    if (n < wn) return false;
    for (size_t i = 0; i < wn; i++) {
        if ((s[i] | 0x20) != (w[i] | 0x20)) return false;
    }
    if (n == wn) return true;
    unsigned char c = (unsigned char)s[wn];
    return !(c == '_' || c >= 0x80 || (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z'));
}

/* Spaces and comments from i on. */
static size_t skip_blank(const char *s, size_t n, size_t i) {
    for (;;) {
        while (i < n && (s[i] == ' ' || s[i] == '\n' || s[i] == '\t' || s[i] == '\r' || s[i] == '\f')) i++;
        if (i + 1 < n && s[i] == '-' && s[i + 1] == '-') {
            while (i < n && s[i] != '\n') i++;
        } else if (i + 1 < n && s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (i + 1 < n && !(s[i] == '*' && s[i + 1] == '/')) i++;
            i = i + 2 < n ? i + 2 : n;
        } else {
            return i;
        }
    }
}

static bool name_byte(unsigned char c) {
    return c == '_' || c == '$' || c >= 0x80 || (c >= '0' && c <= '9') || ((c | 0x20) >= 'a' && (c | 0x20) <= 'z');
}

/* WITH …: is the statement after the list of tables a SELECT (or VALUES)?
 * Walks over names and what stands in parentheses (strings, quoted names
 * and comments inside skipped) to the first of the words that begin a
 * statement. Anything unexpected: false (the main session runs it). */
static bool with_select(const char *s, size_t n, size_t i) {
    int depth = 0;
    while (i < n) {
        i = skip_blank(s, n, i);
        if (i >= n) return false;
        char c = s[i];
        if (c == '\'' || c == '"' || c == '`' || c == '[') {
            char end = c == '[' ? ']' : c;
            for (i++; i < n && s[i] != end; i++) {}
            i++; /* (a doubled quote starts the next piece: the same walk) */
        } else if (c == '(') {
            depth++, i++;
        } else if (c == ')') {
            if (--depth < 0) return false;
            i++;
        } else if (name_byte((unsigned char)c)) {
            size_t b = i;
            while (i < n && name_byte((unsigned char)s[i])) i++;
            if (depth) continue;
            if (word(s + b, n - b, "select", 6) || word(s + b, n - b, "values", 6)) return true;
            if (word(s + b, n - b, "insert", 6) || word(s + b, n - b, "update", 6) ||
                word(s + b, n - b, "delete", 6) || word(s + b, n - b, "replace", 7)) {
                return false;
            }
        } else {
            i++;
        }
    }
    return false;
}

/* word() for six letters at once (this runs for every statement). */
static bool word6(const char *s, size_t n, const char *w) {
    if (n < 7) return word(s, n, w, 6);
    uint64_t a = 0, b = 0;
    memcpy(&a, s, 6);
    memcpy(&b, w, 6);
    return (a | 0x2020202020202020ULL) == (b | 0x2020202020202020ULL) && !name_byte((unsigned char)s[6]);
}

bool pipeline_candidate(const char *s, size_t n) {
    size_t i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\n')) i++;
    if (i < n && (unsigned char)s[i] < 'A') i = skip_blank(s, n, i); /* (other blanks, comments) */
    s += i, n -= i;
    char c = n ? (char)(s[0] | 0x20) : 0;
    if (c == 's') return word6(s, n, "select");
    if (c == 'v') return word6(s, n, "values");
    return c == 'w' && word(s, n, "with", 4) && with_select(s, n, 4);
}

/* ---- the workers ---- */

/* Empties a job's buffer; a long one is given back (every slot would
 * keep the longest statement or answer it ever held). */
static void slot_clear(StrBuf *sb) {
    if (sb->cap > (size_t)1 << 20) {
        sb_free(sb);
        sb_init(sb);
    } else {
        sb_clear(sb);
    }
}

/* ---- method batched: answers in batches ---- */

/* Is it time to hand the waiting answers to the system? Lock held. Not yet
 * while more statements wait to be begun (every core runs one: the client
 * would wake on one of them), unless enough answers have come together,
 * the first of them has waited long enough, or the statements are not
 * quick ones (waking the client is little next to such a statement, and
 * its answer should not wait for another).
 * Enough: what the client has to read when the engine is done is work
 * that could have been done meanwhile, so the batch grows with the time
 * the run's statements take: at some microseconds of the client's time an
 * answer, a batch then costs it about as long as two statements take the
 * engine. (Searches of 150 us: 37 answers; of 40 us: 10.) */
static bool due(const Pipeline *p, int64_t now) {
    if (p->next == p->tail || now - p->unsent_at >= p->batch_ns) return true;
    const int64_t each = p->run_jobs ? p->run_ns / (int64_t)p->run_jobs : 0;
    if (each >= p->batch_ns) return true;
    uint64_t most = (uint64_t)(each / BATCH_STEP_NS);
    if (most < BATCH_LEAST) most = BATCH_LEAST;
    if (most > p->batch_most) most = p->batch_most;
    return p->unsent >= most;
}

/* Hands the waiting answers to the system. Lock held, and let go of while
 * writing: the client wakes on the writer's core as a rule (it has waited
 * for long, the writer has not), and with the lock held every other thread
 * would wait for the client as well. One thread writes at a time (the
 * answers stay in order); what becomes due meanwhile it writes too. */
static void send_answers(Pipeline *p) {
    if (p->writing || !p->pend.len) return;
    p->writing = true;
    do {
        StrBuf t = p->pend;
        p->pend = p->sending;
        p->sending = t;
        p->n_sent += p->unsent;
        p->n_writes++;
        p->unsent = 0;
        pthread_mutex_unlock(&p->mu);
        fwrite(p->sending.buf, 1, p->sending.len, p->out->fp);
        fflush(p->out->fp);
        pthread_mutex_lock(&p->mu);
        slot_clear(&p->sending);
    } while (p->pend.len && due(p, pipeline_now()));
    p->writing = false;
    if (p->sendwait) pthread_cond_broadcast(&p->sent);
}

/* All of them, now: returns when nothing waits and nobody writes. Lock
 * held, and let go of meanwhile. */
static void send_all(Pipeline *p) {
    for (;;) {
        if (p->writing) {
            p->sendwait++;
            pthread_cond_wait(&p->sent, &p->mu);
            p->sendwait--;
        } else if (p->pend.len) {
            send_answers(p);
        } else {
            return;
        }
    }
}

/* The answers that are ready, in input order, to the output (method
 * batched: to the batch, which may let go of the lock to write). Lock held. */
static void print_ready(Pipeline *p) {
    uint64_t any = 0;
    while (p->head < p->next) {
        Job *j = &p->jobs[p->head % p->window];
        if (j->state != J_DONE) break;
        if (p->batches) sb_append(&p->pend, j->out.buf, j->out.len);
        else fwrite(j->out.buf, 1, j->out.len, p->out->fp);
        p->held_bytes -= j->out.len;
        slot_clear(&j->out);
        j->state = J_FREE;
        p->head++;
        any++;
    }
    if (!any) return;
    if (p->sleepers) pthread_cond_broadcast(&p->work); /* (those that waited for room) */
    if (!p->batches) {
        fflush(p->out->fp);
        return;
    }
    const int64_t now = pipeline_now();
    if (!p->unsent) p->unsent_at = now;
    p->unsent += any;
    if (p->pend.len > PEND_BYTES) send_all(p); /* (a client that does not read: nothing piles up) */
    else if (due(p, now)) send_answers(p);
}

/* Is what the main thread waits for there? Lock held. */
static bool reached(const Pipeline *p) { return p->back ? p->running == 0 : p->head >= p->until; }

/* Is there a statement for a thread to begin? Lock held. (The one whose
 * answer is printed next is always begun.) */
static bool job_waits(const Pipeline *p) {
    return p->active && !p->back && p->next < p->tail && (p->held_bytes < HELD_BYTES || p->next == p->head);
}

/* Takes the next statement and runs it on session db (the caller's own),
 * then notes its answer and prints what is ready. Lock held, and let go of
 * while the statement runs. */
static void run_next(Pipeline *p, Db *db) {
    bool probe = p->next < PROBE_FIRST || p->next % PROBE == 0;
    Job *j = &p->jobs[p->next++ % p->window];
    j->state = J_RUNNING;
    p->running++;
    double recall = p->recall;
    /* (method batched: this was the last statement that waited: no thread
     * looks at the waiting answers again before one of the running
     * statements ends, however long that takes) */
    if (p->unsent && p->next == p->tail) send_answers(p);
    pthread_mutex_unlock(&p->mu);

    vector_recall_set(recall);
    int64_t c0 = probe ? thread_cpu() : 0;
    long s0 = probe ? thread_sleeps() : 0;
    int64_t t0 = pipeline_now();
    Output o;
    out_init_buf(&o, &j->out);
    bool done = db_execute_read(db, j->text.buf, j->text.len, j->line, j->col, &o);
    out_free(&o);
    int64_t ns = pipeline_now() - t0;
    int64_t cpu = probe ? thread_cpu() - c0 : 0;
    /* (where sleeps are not counted: it had the processor for half the time at most) */
    bool slept = probe && (s0 < 0 ? cpu * 2 <= ns : thread_sleeps() != s0);

    pthread_mutex_lock(&p->mu);
    p->running--;
    p->run_ns += ns;
    p->run_jobs++;
    p->run_own += db == p->own;
    if (probe && done) {
        p->probe_cpu += cpu;
        p->probe_wall += ns;
        p->probes++;
        p->slept += slept;
    }
    if (done) {
        j->state = J_DONE;
        p->held_bytes += j->out.len;
        print_ready(p);
    } else {
        j->state = J_BACK;
        p->back = true;
        p->loads |= db_reader_wants_table(db);
    }
}

/* Area worker_wake, method apart: every sleeping worker (the first
 * APART_MOST, and no more than there are other cores) is to wake on a
 * core of its own, none on this thread's. The
 * main thread calls it before it hands out the first statement of a run
 * that follows a wait for input. Lock held.
 *
 * Why: the kernel wakes a thread on the core it ran on last, or on the
 * waker's, unless it sees an idle one; and the core of a virtual machine
 * that has halted, with its host thread off the processor, does not count
 * as idle to it. After a pause the main thread is woken where the client
 * wrote, which is often the core the worker went to sleep on: the worker
 * then waits behind the main thread for the end of its time slice, about
 * 1 ms, while the other core sleeps on (always so in the first run of a
 * process: its worker was made on the core the main thread was not on).
 * The affinity is only for the wake-up: the worker gives it back as soon
 * as it runs (worker_main), so the kernel can move it like any thread. */
static void wake_apart(Pipeline *p) {
#ifdef __linux__
    const int me = sched_getcpu();
    if (me < 0 || sched_getaffinity(0, sizeof p->cores, &p->cores) != 0 || !CPU_ISSET(me, &p->cores) || CPU_COUNT(&p->cores) < 2) return;
    int c = me, sent = 0;
    for (int i = 0; i < p->nworkers && sent < APART_MOST; i++) {
        Worker *w = &p->w[i];
        if (!w->asleep) continue;
        do c = (c + 1) % CPU_SETSIZE;
        while (c != me && !CPU_ISSET(c, &p->cores));
        if (c == me) break; /* (more workers than other cores: the rest wake where the kernel puts them) */
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(c, &one);
        if (pthread_setaffinity_np(w->th, sizeof one, &one) == 0) w->sent = true;
        sent++;
    }
#else
    (void)p;
#endif
}

static void *worker_main(void *arg) {
    Worker *w = arg;
    Pipeline *p = w->p;
    threads_alone = true; /* (the cores are taken by whole statements) */
    pool_nosplit = true;
    pthread_mutex_lock(&p->mu);
    for (;;) {
        while (!p->quit && !job_waits(p)) {
            p->sleepers++;
            w->asleep = true;
            pthread_cond_wait(&p->work, &p->mu);
            w->asleep = false;
            p->sleepers--;
        }
        if (p->quit) break;
#ifdef __linux__
        if (w->sent) { /* (awake where wake_apart sent it) */
            w->sent = false;
            pthread_setaffinity_np(pthread_self(), sizeof p->cores, &p->cores);
        }
#endif
        run_next(p, w->db);
        if (p->waits && reached(p)) {
            p->waits = false;
            ssize_t n;
            do n = write(p->wake[1], "", 1);
            while (n < 0 && errno == EINTR);
        }
    }
    pthread_mutex_unlock(&p->mu);
    db_close(w->db); /* (here: it frees what this thread keeps for its statements) */
    w->db = NULL;
    return NULL;
}

/* Starts the threads on first use; false if there are none to be had. */
static bool start(Pipeline *p) {
    if (p->started) return !p->failed;
    p->started = true;
    p->failed = true;
    if (pipe(p->wake) != 0) {
        p->nworkers = 0;
        return false;
    }
    for (int i = 0; i < 2; i++) {
        fcntl(p->wake[i], F_SETFL, fcntl(p->wake[i], F_GETFL) | O_NONBLOCK);
        fcntl(p->wake[i], F_SETFD, FD_CLOEXEC);
    }
    hub_choose_kernels();
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, STACK_BYTES);
    int n = 0;
    for (; n < p->nworkers; n++) {
        Worker *w = &p->w[n];
        w->p = p;
        w->db = db_reader_open();
        if (!w->db) break;
        if (pthread_create(&w->th, &at, worker_main, w) != 0) {
            db_close(w->db);
            w->db = NULL;
            break;
        }
    }
    pthread_attr_destroy(&at);
    p->nworkers = n;
    p->own = n ? db_reader_open() : NULL;
    p->failed = !p->own;
    return !p->failed;
}

Pipeline *pipeline_new(Db *db, Output *out) {
    if (strcmp(default_method("statements"), "serial") == 0) return NULL;
    int n = threads_max();
    if (n < 2 || !out->fp || !out->json) return NULL;
    Pipeline *p = xcalloc(1, sizeof *p);
    p->db = db;
    p->out = out;
    p->nworkers = n - 1; /* (with the main thread: as many as the program may use, threads.h) */
    p->w = xcalloc((size_t)p->nworkers, sizeof *p->w);
    p->wake[0] = p->wake[1] = -1;
    pthread_mutex_init(&p->mu, NULL);
    pthread_cond_init(&p->work, NULL);
    pthread_cond_init(&p->sent, NULL);
    sb_init(&p->pend);
    sb_init(&p->sending);
    p->window = (uint64_t)n * WINDOW_EACH > WINDOW_LEAST ? (uint64_t)n * WINDOW_EACH : WINDOW_LEAST;
    p->jobs = xcalloc(p->window, sizeof *p->jobs);
    for (uint64_t i = 0; i < p->window; i++) {
        sb_init(&p->jobs[i].text);
        sb_init(&p->jobs[i].out);
    }
    p->min_ns = 20000;
    const char *env = getenv("MINIDB_STATEMENTS_MIN_US");
    if (env && *env) {
        char *end;
        long us = strtol(env, &end, 10);
        if (!*end && us >= 0 && us <= 1000000000) p->min_ns = (int64_t)us * 1000;
    }
    p->batches = strcmp(default_method("statements"), "batched") == 0;
    p->early = strcmp(default_method("worker_wake"), "early") == 0;
    p->apart = p->early || strcmp(default_method("worker_wake"), "apart") == 0;
    p->embeds = embed_ahead_on();
    p->batch_most = BATCH;
    p->batch_ns = (int64_t)BATCH_US * 1000;
    env = getenv("MINIDB_STATEMENTS_BATCH");
    if (env && *env) {
        char *end;
        long n = strtol(env, &end, 10);
        if (!*end && n >= 1 && n <= 1000000000) p->batch_most = (uint64_t)n;
    }
    env = getenv("MINIDB_STATEMENTS_BATCH_US");
    if (env && *env) {
        char *end;
        long us = strtol(env, &end, 10);
        if (!*end && us >= 0 && us <= 1000000000) p->batch_ns = (int64_t)us * 1000;
    }
    return p;
}

bool pipeline_batches(const Pipeline *p) { return p->batches; }

void pipeline_trace(const Pipeline *p) {
    if (!p) return;
    const char *env = getenv("MINIDB_EMBED_QUERIES_TRACE"); /* (a switch of its own: tools read the other lines) */
    if (p->embeds && env && *env && *env != '0') {
        uint64_t n[EMBED_AHEAD_COUNTS];
        embed_ahead_counts(n);
        fprintf(stderr, "minidb: embed_queries together: %llu texts noted, %llu made in %llu batches, %llu times by two threads\n",
                (unsigned long long)n[0], (unsigned long long)n[1], (unsigned long long)n[2], (unsigned long long)n[3]);
    }
    env = getenv("MINIDB_STATEMENTS_TRACE");
    if (!env || !*env || *env == '0') return;
    fprintf(stderr, "minidb: statements parallel: %llu runs, %llu statements in them, %llu given back, %d threads"
                    "%s%.0llu\n",
            (unsigned long long)p->n_runs, (unsigned long long)p->n_jobs, (unsigned long long)p->n_back,
            p->started && !p->failed ? p->nworkers + 1 : 0, p->n_held ? "; runs ended for waiting on each other: " : "",
            (unsigned long long)p->n_held);
    if (p->batches) {
        fprintf(stderr, "minidb: statements batched: %llu answers of runs handed over in %llu writes\n",
                (unsigned long long)p->n_sent, (unsigned long long)p->n_writes);
    }
    /* (area worker_wake: a worker that woke behind the main thread shows here) */
    fprintf(stderr, "minidb: statements parallel: the main thread ran %llu of them itself, %llu of the first run's %llu\n",
            (unsigned long long)p->n_own, (unsigned long long)p->first_own, (unsigned long long)p->first_jobs);
}

void pipeline_free(Pipeline *p) {
    if (!p) return;
    pthread_mutex_lock(&p->mu);
    p->quit = true;
    pthread_cond_broadcast(&p->work);
    pthread_mutex_unlock(&p->mu);
    for (int i = 0; p->started && i < p->nworkers; i++) pthread_join(p->w[i].th, NULL);
    db_close(p->own);
    for (uint64_t i = 0; i < p->window; i++) {
        sb_free(&p->jobs[i].text);
        sb_free(&p->jobs[i].out);
    }
    free(p->jobs);
    for (int i = 0; i < 2; i++) {
        if (p->wake[i] >= 0) close(p->wake[i]);
    }
    sb_free(&p->pend);
    sb_free(&p->sending);
    pthread_cond_destroy(&p->sent);
    pthread_cond_destroy(&p->work);
    pthread_mutex_destroy(&p->mu);
    free(p->w);
    free(p);
}

/* ---- the main thread ---- */

void pipeline_note(Pipeline *p, int64_t ns) { p->avg_ns = (p->avg_ns * 3 + ns) / 4; }

PipelineLook pipeline_look(Pipeline *p, const char *text, size_t len) {
    if (!pipeline_candidate(text, len)) return PL_PLAIN;
    /* Area worker_wake, method early: the first candidates of a process
     * that has its threads already (it has worked before: pipeline_idle)
     * are not timed one by one first; the first run judges them itself
     * (`light` in pipeline_run, after LIGHT_AFTER statements). Timing the
     * first statement alone left the other cores with nothing to do for
     * as long as it took, and the first statement of a process is its
     * slowest. */
    const bool first = p->early && p->avg_ns == 0 && p->n_runs == 0 && p->started && !p->failed;
    if (p->avg_ns < p->min_ns && !first) return p->sample++ % SAMPLE == 0 ? PL_TIMED : PL_PLAIN;
    /* (with very many tables, handing them to the readers costs more than
     * two statements side by side save) */
    if (p->failed || p->attach_ns > p->avg_ns / 2) return PL_TIMED;
    if (p->skip) {
        p->skip--;
        return PL_TIMED;
    }
    return PL_RUN;
}

bool pipeline_ready(Pipeline *p) { return db_reader_ok(p->db) && start(p); }

void pipeline_idle(Pipeline *p, const StmtReader *rd) {
    enum { WORK_NS = 5000000 };
    p->paused = true; /* (only the main thread reads or writes it) */
    struct timespec ts;
    if (p->started || clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts) != 0) return;
    if ((ts.tv_sec == 0 && ts.tv_nsec < WORK_NS) || reader_over(rd)) return;
    start(p);
}

/* Waits until head reaches `until` (or, after a job was given back, until
 * none runs), or until input arrives on fd (fd < 0: not for that). True:
 * there is input. Lock held, and let go of while waiting. */
static bool wait_for(Pipeline *p, uint64_t until, int fd) {
    p->until = until;
    if (reached(p)) return false;
    if (p->batches) { /* the client may be waiting for these, and a core is free for it now */
        send_all(p);
        if (reached(p)) return false;
    }
    p->waits = true;
    pthread_mutex_unlock(&p->mu);
    struct pollfd f[2] = {{.fd = p->wake[0], .events = POLLIN}, {.fd = fd, .events = POLLIN}};
    int n = poll(f, fd >= 0 ? 2 : 1, -1);
    bool input = n > 0 && fd >= 0 && f[1].revents != 0;
    char buf[64];
    while (read(p->wake[0], buf, sizeof buf) > 0) {}
    pthread_mutex_lock(&p->mu);
    p->waits = false;
    return input;
}

bool pipeline_run(Pipeline *p, StmtReader *rd, const char **text, size_t *len, int *line, int *col) {
    out_sync(p->out);
    int64_t t0 = pipeline_now();
    for (int i = 0; i < p->nworkers; i++) db_reader_attach(p->w[i].db, p->db);
    db_reader_attach(p->own, p->db);
    p->attach_ns = pipeline_now() - t0;
    /* (this thread is one of those that run whole statements, for now) */
    const bool alone = threads_alone, nosplit = pool_nosplit;
    threads_alone = pool_nosplit = true;
    pthread_mutex_lock(&p->mu);
    rows_threaded = true;
    p->recall = vector_recall();
    p->head = p->next = p->tail = 0;
    p->held_bytes = 0;
    p->run_ns = 0;
    p->run_jobs = 0;
    p->run_own = 0;
    p->probe_cpu = p->probe_wall = 0;
    p->probes = p->slept = 0;
    p->back = p->loads = false;
    p->active = true;
    bool have = true;  /* *text is a statement not handed out */
    bool stop = false; /* no more are handed out in this run */
    bool held = false; /* … because its statements wait for each other */
    for (;;) {
        const bool handing = !p->back && have && !stop && p->tail - p->head < p->window;
        if (p->embeds) embed_ahead_coming(handing);
        if (p->back) {
            if (p->running == 0) break;
            wait_for(p, 0, -1);
            continue;
        }
        if (handing) {
            bool light = p->run_jobs >= LIGHT_AFTER && p->run_ns / (int64_t)p->run_jobs < p->min_ns / 2;
            /* statements most of which went to sleep, and that had the
             * processor for well under the time they took, waited for each
             * other (one lock they all need): side by side they gain
             * nothing. (Short of processor time alone they may be for
             * other programs on the machine, the client among them.) */
            held = p->probes >= PROBES && p->slept * 2 > p->probes && p->probe_cpu * 10 < p->probe_wall * 7;
            if (light || held || !pipeline_candidate(*text, *len) || !db_reader_fresh(p->db)) {
                stop = true;
                continue;
            }
            Job *j = &p->jobs[p->tail % p->window];
            slot_clear(&j->text);
            sb_append(&j->text, *text, *len);
            if (p->embeds) embed_ahead_scan(*text, *len);
            j->line = *line;
            j->col = *col;
            j->state = J_QUEUED;
            p->tail++;
            if (p->sleepers) {
                if (p->apart && p->paused) wake_apart(p);
                p->paused = false;
                pthread_cond_signal(&p->work);
            }
            pthread_mutex_unlock(&p->mu);
            have = reader_next_ready(rd, text, len, line, col);
            pthread_mutex_lock(&p->mu);
            continue;
        }
        if (!have && !stop && !reader_ended(rd)) { /* what has arrived meanwhile (never waits) */
            pthread_mutex_unlock(&p->mu);
            have = reader_next_ready(rd, text, len, line, col);
            pthread_mutex_lock(&p->mu);
            if (have) continue;
        }
        /* nothing to hand out right now: a statement for this thread */
        if (job_waits(p)) {
            run_next(p, p->own);
            continue;
        }
        if (have && !stop) { /* the window is full, all begun: room in it */
            wait_for(p, p->head + 1, -1);
            continue;
        }
        if (p->head == p->tail) break; /* all answered */
        if (stop || reader_ended(rd)) {
            wait_for(p, p->next < p->tail ? p->head + 1 : p->tail, -1);
            continue;
        }
        /* nothing complete in memory: answers (the rest, or room to begin
         * the next statement), or more input */
        if (wait_for(p, p->next < p->tail ? p->head + 1 : p->tail, rd->fd)) {
            pthread_mutex_unlock(&p->mu);
            have = reader_next_ready(rd, text, len, line, col);
            pthread_mutex_lock(&p->mu);
        }
    }
    p->active = false;
    if (p->embeds) {
        embed_ahead_coming(false);
        embed_ahead_clear(); /* (no statement runs now) */
    }
    if (p->batches) send_all(p);
    bool back = p->back;
    uint64_t from = p->head, to = p->tail, done = p->run_jobs;
    if (done) p->avg_ns = p->run_ns / (int64_t)done;
    if (!p->n_runs) p->first_own = p->run_own, p->first_jobs = done;
    p->n_own += p->run_own;
    p->n_runs++;
    p->n_jobs += done;
    p->n_back += back;
    p->n_held += held;
    pthread_mutex_unlock(&p->mu);
    /* (no worker is in a statement, and none takes one) */
    for (int i = 0; i < p->nworkers; i++) db_reader_detach(p->w[i].db, p->db);
    db_reader_detach(p->own, p->db);
    rows_threaded = false;
    threads_alone = alone;
    pool_nosplit = nosplit;
    if (back) {
        const char *env = getenv("MINIDB_STATEMENTS_TRACE");
        if (env && *env == '2') {
            const Job *j = &p->jobs[from % p->window];
            fprintf(stderr, "minidb: statements parallel: given back: %.200s\n", j->text.buf);
        }
        /* the statement given back and all after it: here, in order */
        for (uint64_t k = from; k < to; k++) {
            Job *j = &p->jobs[k % p->window];
            slot_clear(&j->out);
            j->state = J_FREE;
            db_execute(p->db, j->text.buf, j->text.len, j->line, j->col, p->out);
        }
    }
    if (back && p->loads) { /* (the next ones have that table: on at once, unless this goes on and on) */
        p->skip = p->load_skip;
        p->load_skip = p->load_skip ? p->load_skip * 2 : 1;
    } else if (back || held) {
        /* (a statement given back may be the only one of its kind; a lock
         * that all need will be needed by the next ones too) */
        p->backoff = p->backoff ? (p->backoff < 4096 ? p->backoff * 2 : p->backoff) : held ? 128 : 8;
        p->skip = p->backoff;
    } else if (done >= p->window) {
        p->backoff = 0;
    }
    if (!have) return reader_next(rd, text, len, line, col);
    if (to == 0 && !p->skip) p->skip = 1; /* nothing was handed out: this statement is the caller's to run */
    return true;
}
