#include "threads.h"
#include "util.h"

#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

int threads_max(void) {
    static int n;
    if (n) return n;
    const char *env = getenv("MINIDB_THREADS");
    long v = env ? strtol(env, NULL, 10) : 0;
    if (v <= 0) {
#ifdef CPU_COUNT
        cpu_set_t set; /* (cores this process may use: taskset, containers) */
        if (sched_getaffinity(0, sizeof set, &set) == 0) v = CPU_COUNT(&set);
#endif
        if (v <= 0) v = sysconf(_SC_NPROCESSORS_ONLN);
    }
    n = v < 1 ? 1 : v > 1 << 16 ? 1 << 16 : (int)v;
    return n;
}

_Thread_local bool threads_alone;

void threads_run(void *jobs, size_t job_size, int n, void *(*fn)(void *)) {
    char *base = jobs;
    if (n <= 1 || threads_alone) {
        for (int k = 0; k < n; k++) fn(base + (size_t)k * job_size);
        return;
    }
    pthread_t *tid = xmalloc(sizeof *tid * (size_t)n);
    bool *started = xmalloc(sizeof *started * (size_t)n);
    for (int k = 1; k < n; k++) started[k] = pthread_create(&tid[k], NULL, fn, base + (size_t)k * job_size) == 0;
    fn(base);
    for (int k = 1; k < n; k++) {
        if (started[k]) pthread_join(tid[k], NULL);
        else fn(base + (size_t)k * job_size);
    }
    free(started);
    free(tid);
}

/* ---- jobs that waiting threads join ---- */

typedef struct Share {
    char *jobs;
    size_t size;
    int n, next, running; /* running: at other threads */
    void *(*fn)(void *);
    struct Share *after;
} Share;

static pthread_mutex_t share_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t share_done = PTHREAD_COND_INITIALIZER;
static Share *shares; /* with jobs that nobody has begun, maybe */

int threads_shared_jobs(void) { return threads_max() * (threads_alone ? 4 : 1); }

void threads_shared(void *jobs, size_t job_size, int n, void *(*fn)(void *)) {
    if (n <= 1 || !threads_alone) {
        threads_run(jobs, job_size, n, fn);
        return;
    }
    Share s = {.jobs = jobs, .size = job_size, .n = n, .fn = fn};
    pthread_mutex_lock(&share_mu);
    s.after = shares;
    shares = &s;
    while (s.next < n) {
        char *job = s.jobs + (size_t)s.next++ * s.size;
        pthread_mutex_unlock(&share_mu);
        fn(job);
        pthread_mutex_lock(&share_mu);
    }
    Share **at = &shares;
    while (*at != &s) at = &(*at)->after;
    *at = s.after;
    while (s.running) pthread_cond_wait(&share_done, &share_mu);
    pthread_mutex_unlock(&share_mu);
}

/* One job of somebody else; false if there is none to begin. */
static bool help(void) {
    pthread_mutex_lock(&share_mu);
    Share *s = shares;
    while (s && s->next >= s->n) s = s->after;
    if (s) {
        char *job = s->jobs + (size_t)s->next++ * s->size;
        s->running++;
        pthread_mutex_unlock(&share_mu);
        s->fn(job);
        pthread_mutex_lock(&share_mu);
        if (--s->running == 0) pthread_cond_broadcast(&share_done);
    }
    pthread_mutex_unlock(&share_mu);
    return s != NULL;
}

void threads_lock(pthread_mutex_t *mu) {
    if (pthread_mutex_trylock(mu) == 0) return;
    /* (the jobs are there a moment after the lock was taken, if at all) */
    for (int tries = 0; threads_alone && tries < 40; tries++) {
        if (help()) {
            tries = 0;
        } else {
            struct timespec ts = {0, 20000};
            nanosleep(&ts, NULL);
        }
        if (pthread_mutex_trylock(mu) == 0) return;
    }
    pthread_mutex_lock(mu);
}
