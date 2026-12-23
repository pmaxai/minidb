/* The next waiting statement parsed on a second thread: see ahead.h. */
#include "ahead.h"

#include "arena.h"
#include "error.h"
#include "methods.h"
#include "parser.h"
#include "pipeline.h"
#include "threads.h"
#include "util.h"

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define STACK_BYTES ((size_t)16 << 20) /* (as the threads that run whole statements: pipeline.c) */

enum { S_FREE, S_ASKED, S_PARSING, S_DONE, S_TAKEN };
enum {
    MAX_BYTES = 4 << 20, /* longer statements are left to the main thread (two trees at once) */
    ASK_NS = 10000,      /* what asking and taking cost the main thread, about */
    WINDOW = 32,         /* statements after which the gain is looked at */
    SKIP_FIRST = 64,
    SKIP_MOST = 8192,
    SPIN_NS = 100000,    /* the thread stays awake this long after a parse */
};

static inline void cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    __asm__ __volatile__("yield");
#endif
}

enum { NSLOTS = 3 }; /* the statement that runs, the next one and the one after it */

typedef struct Slot {
    const char *text;
    size_t len;
    Arena arena;
    Stmt *st;
    int state;
    int depth;  /* statements until its turn: 1 for the next one */
    int64_t ns; /* the parse took */
} Slot;

struct Ahead {
    size_t min;           /* statements shorter than this are not parsed ahead */
    pthread_t th;
    bool started, failed; /* the thread was asked for; it could not be had */
    pthread_mutex_t mu;   /* the slots' states */
    pthread_cond_t work;  /* for the thread: a slot was asked for, or quit */
    pthread_cond_t done;  /* for the main thread: a parse has ended */
    Slot s[NSLOTS];
    Slot *taken;          /* the slot whose tree the main thread has (ahead_take), until ahead_done */
    bool pending[2];      /* the next statement, and the one after it, were asked about */
    bool sleeping, quit;
    bool asked;           /* a slot was asked for (read without the lock while the thread stays awake) */
    /* does it pay: nanoseconds the trees of this window saved the main thread */
    int64_t saved_ns;
    unsigned in_window, skip, backoff;
    unsigned long n_asked, n_taken, n_waited, n_back, n_skipped; /* (trace) */
    int64_t ns_parse, ns_wait;
};

static void *parser_main(void *arg) {
    Ahead *a = arg;
    pthread_mutex_lock(&a->mu);
    while (!a->quit) {
        Slot *s = NULL; /* the one whose turn comes first */
        for (int i = 0; i < NSLOTS; i++) {
            if (a->s[i].state == S_ASKED && (!s || a->s[i].depth < s->depth)) s = &a->s[i];
        }
        if (!s) {
            /* awake for a moment: in a load the next statement is asked
             * for soon, and waking up takes as long as half its parse */
            __atomic_store_n(&a->asked, false, __ATOMIC_RELEASE); /* (one asked for may have been called off) */
            pthread_mutex_unlock(&a->mu);
            const int64_t until = pipeline_now() + SPIN_NS;
            while (!__atomic_load_n(&a->asked, __ATOMIC_ACQUIRE) && pipeline_now() < until) cpu_relax();
            pthread_mutex_lock(&a->mu);
            if (a->quit) break;
            if (!__atomic_load_n(&a->asked, __ATOMIC_ACQUIRE)) {
                a->sleeping = true;
                pthread_cond_wait(&a->work, &a->mu);
                a->sleeping = false;
            }
            continue;
        }
        s->state = S_PARSING;
        bool more = false;
        for (int i = 0; i < NSLOTS; i++) more = more || a->s[i].state == S_ASKED;
        __atomic_store_n(&a->asked, more, __ATOMIC_RELEASE);
        pthread_mutex_unlock(&a->mu);
        const int64_t t0 = pipeline_now();
        arena_reset(&s->arena);
        DbError err = {0};
        Stmt *st = parse_statement(&s->arena, s->text, s->len, &err);
        const int64_t ns = pipeline_now() - t0;
        pthread_mutex_lock(&a->mu);
        s->st = err.set ? NULL : st;
        s->ns = ns;
        s->state = S_DONE;
        pthread_cond_broadcast(&a->done);
    }
    pthread_mutex_unlock(&a->mu);
    return NULL;
}

Ahead *ahead_new(void) {
    const char *method = default_method("statements"); /* (batched: ahead, and answers in batches: pipeline.h) */
    if ((strcmp(method, "ahead") != 0 && strcmp(method, "batched") != 0) || threads_max() < 2) return NULL;
    Ahead *a = xcalloc(1, sizeof *a);
    a->min = 4096;
    a->backoff = SKIP_FIRST;
    const char *env = getenv("MINIDB_STATEMENTS_AHEAD_MIN");
    if (env && *env) {
        char *end;
        long n = strtol(env, &end, 10);
        if (!*end && n >= 0) a->min = (size_t)n;
    }
    pthread_mutex_init(&a->mu, NULL);
    pthread_cond_init(&a->work, NULL);
    pthread_cond_init(&a->done, NULL);
    for (int i = 0; i < NSLOTS; i++) arena_init(&a->s[i].arena, 64 * 1024);
    return a;
}

void ahead_free(Ahead *a) {
    if (!a) return;
    pthread_mutex_lock(&a->mu);
    a->quit = true;
    pthread_cond_broadcast(&a->work);
    pthread_mutex_unlock(&a->mu);
    if (a->started && !a->failed) pthread_join(a->th, NULL);
    for (int i = 0; i < NSLOTS; i++) arena_free(&a->s[i].arena);
    pthread_cond_destroy(&a->work);
    pthread_cond_destroy(&a->done);
    pthread_mutex_destroy(&a->mu);
    free(a);
}

bool ahead_wants(const Ahead *a, const char *text, size_t len) {
    if (len < a->min || len > MAX_BYTES) return false;
    return !a->min || !pipeline_candidate(text, len); /* (a SELECT: quick to parse, and runs take it) */
}

void ahead_ask(Ahead *a, const char *text, size_t len, int depth) {
    if (a->pending[depth - 1]) return; /* (asked about when it was one further away) */
    a->pending[depth - 1] = true;
    if (!ahead_wants(a, text, len) || a->failed) return;
    if (a->skip) {
        a->skip--;
        a->n_skipped++;
        return;
    }
    if (!a->started) {
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, STACK_BYTES);
        a->started = true;
        a->failed = pthread_create(&a->th, &at, parser_main, a) != 0;
        pthread_attr_destroy(&at);
        if (a->failed) return;
    }
    pthread_mutex_lock(&a->mu);
    for (int i = 0; i < NSLOTS; i++) {
        Slot *s = &a->s[i];
        if (s->state != S_FREE) continue;
        s->text = text;
        s->len = len;
        s->depth = depth;
        s->state = S_ASKED;
        a->n_asked++;
        __atomic_store_n(&a->asked, true, __ATOMIC_RELEASE);
        if (a->sleeping) pthread_cond_signal(&a->work);
        break;
    }
    pthread_mutex_unlock(&a->mu);
}

/* A statement asked for has had its turn: what did asking save? */
static void note(Ahead *a, int64_t saved_ns) {
    a->saved_ns += saved_ns - ASK_NS;
    if (++a->in_window < WINDOW) return;
    if (a->saved_ns > 0 || !a->min) {
        a->backoff = SKIP_FIRST;
    } else {
        a->skip = a->backoff;
        if (a->backoff < SKIP_MOST) a->backoff *= 2;
    }
    a->saved_ns = 0;
    a->in_window = 0;
}

/* Ends what the thread has to do with s, under a->mu: a parse not begun
 * is called off, one under way waited for. Returns the nanoseconds
 * waited; s is then done (its tree, or none after an error) or free. */
static int64_t settle(Ahead *a, Slot *s) {
    int64_t waited = 0;
    if (s->state == S_ASKED) {
        s->state = S_FREE;
        a->n_back++;
    } else if (s->state == S_PARSING) {
        const int64_t t0 = pipeline_now();
        while (s->state == S_PARSING) pthread_cond_wait(&a->done, &a->mu);
        waited = pipeline_now() - t0;
        a->n_waited++;
        a->ns_wait += waited;
    }
    if (s->state == S_DONE) a->ns_parse += s->ns;
    return waited;
}

Stmt *ahead_take(Ahead *a, const char *text, size_t len) {
    a->pending[0] = a->pending[1];
    a->pending[1] = false;
    if (!a->started || a->failed) return NULL;
    Stmt *st = NULL;
    pthread_mutex_lock(&a->mu);
    for (int i = 0; i < NSLOTS; i++) {
        Slot *s = &a->s[i];
        if (s->state == S_FREE || s->state == S_TAKEN || --s->depth > 0) continue;
        /* (a slot whose turn has come is this statement's; were it not,
         * it is settled all the same: its text may move from here on) */
        const int64_t waited = settle(a, s);
        if (s->state == S_DONE && s->st && s->text == text && s->len == len) {
            st = s->st;
            s->state = S_TAKEN;
            a->taken = s;
            a->n_taken++;
            note(a, s->ns - waited);
        } else {
            s->state = S_FREE;
            note(a, -waited);
        }
    }
    pthread_mutex_unlock(&a->mu);
    return st;
}

void ahead_done(Ahead *a) {
    Slot *s = a->taken;
    if (!s) return;
    a->taken = NULL;
    arena_reset(&s->arena); /* (the thread leaves a taken slot alone) */
    pthread_mutex_lock(&a->mu);
    s->state = S_FREE;
    pthread_mutex_unlock(&a->mu);
}

void ahead_settle(Ahead *a) {
    a->pending[0] = a->pending[1] = false;
    if (!a->started || a->failed) return;
    pthread_mutex_lock(&a->mu);
    for (int i = 0; i < NSLOTS; i++) {
        Slot *s = &a->s[i];
        if (s->state == S_FREE || s->state == S_TAKEN) continue;
        (void)settle(a, s);
        s->state = S_FREE;
    }
    pthread_mutex_unlock(&a->mu);
}

void ahead_trace(const Ahead *a) {
    const char *env = a ? getenv("MINIDB_STATEMENTS_TRACE") : NULL;
    if (!env || !*env || *env == '0') return;
    fprintf(stderr,
            "minidb: statements ahead: %lu asked for, %lu taken (%lu waited for, %.1f ms), %lu not begun in time, "
            "%lu left alone; parsing %.1f ms\n",
            a->n_asked, a->n_taken, a->n_waited, (double)a->ns_wait / 1e6, a->n_back, a->n_skipped,
            (double)a->ns_parse / 1e6);
}
