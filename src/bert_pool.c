/* Helper threads of the text models: see bert_pool.h. */
#include "bert_pool.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "threads.h"
#include "util.h"

typedef struct PoolJob {
    void (*fn)(void *);
    void *arg;
} PoolJob;

static struct {
    pthread_t *th;         /* threads_max() - 1 helpers at most (MINIDB_THREADS) */
    int n;                 /* helpers running */
    pthread_mutex_t mu;
    pthread_cond_t cv, done;
    unsigned gen;          /* job number: helpers run each new one once */
    int inside;            /* helpers running the posted job now */
    bool quit, started, failed;
    PoolJob job;           /* fn NULL once closed by pool_wait */
} pool = {.mu = PTHREAD_MUTEX_INITIALIZER, .cv = PTHREAD_COND_INITIALIZER, .done = PTHREAD_COND_INITIALIZER};

_Thread_local bool pool_nosplit;
_Thread_local int pool_me;
static atomic_int helpers; /* numbers given out */

/* Waiting spins this long before sleeping on the condition variable: the
 * products of one forward pass come every few to some tens of
 * microseconds, and waking a sleeping thread costs about as much, so a
 * split product would gain nothing (2026-12-19). pool.gen, pool.inside
 * and pool.quit are written under pool.mu and read with atomic loads.
 * Every job hands out its parts from a shared counter, so the caller can
 * do them all: pool_wait closes the job and waits only for helpers that
 * entered it. (Waiting for every helper cost 8x per embed() when another
 * process held one of the 2 cores: the descheduled helper had to wake up
 * just to see there was nothing left.) */
enum { SPIN_NS = 100000 };

static long long now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (long long)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static inline void cpu_relax(void) {
#if defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#endif
}

/* Spins until done() or SPIN_NS pass; true if done. */
static bool spin_until(bool (*done)(unsigned), unsigned arg) {
    long long end = 0;
    for (unsigned i = 0;; i++) {
        if (done(arg)) return true;
        if ((i & 255) == 0) {
            long long t = now_ns();
            static long long spin = -1; /* (exploration: POOL_SPIN_US) */
            if (spin < 0) spin = getenv("POOL_SPIN_US") ? atoll(getenv("POOL_SPIN_US")) * 1000 : SPIN_NS;
            if (!end) end = t + spin;
            else if (t > end) return false;
        }
        cpu_relax();
    }
}

static bool new_job(unsigned seen) {
    return __atomic_load_n(&pool.gen, __ATOMIC_ACQUIRE) != seen || __atomic_load_n(&pool.quit, __ATOMIC_ACQUIRE);
}

static bool none_inside(unsigned unused) {
    (void)unused;
    return __atomic_load_n(&pool.inside, __ATOMIC_ACQUIRE) == 0;
}

static void *pool_main(void *arg) {
    /* the job number when the helper was created: a job posted before it
     * got here is still new to it */
    unsigned seen = (unsigned)(uintptr_t)arg;
    pool_nosplit = true;
    pool_me = 1 + atomic_fetch_add(&helpers, 1);
    for (;;) {
        spin_until(new_job, seen);
        pthread_mutex_lock(&pool.mu);
        while (!new_job(seen)) pthread_cond_wait(&pool.cv, &pool.mu);
        if (pool.quit) {
            pthread_mutex_unlock(&pool.mu);
            break;
        }
        seen = pool.gen;
        PoolJob j = pool.job;
        if (!j.fn) { /* closed before this helper got here */
            pthread_mutex_unlock(&pool.mu);
            continue;
        }
        __atomic_add_fetch(&pool.inside, 1, __ATOMIC_ACQ_REL);
        pthread_mutex_unlock(&pool.mu);
        j.fn(j.arg);
        pthread_mutex_lock(&pool.mu);
        if (__atomic_sub_fetch(&pool.inside, 1, __ATOMIC_ACQ_REL) == 0) pthread_cond_signal(&pool.done);
        pthread_mutex_unlock(&pool.mu);
    }
    return NULL;
}

static pthread_mutex_t start_mu = PTHREAD_MUTEX_INITIALIZER;
static bool start(void);

bool pool_ready(void) {
    if (__atomic_load_n(&pool.started, __ATOMIC_ACQUIRE)) return true;
    pthread_mutex_lock(&start_mu);
    bool ok = start();
    pthread_mutex_unlock(&start_mu);
    return ok;
}

static bool start(void) {
    if (pool.started) return true;
    if (pool.failed) return false;
    pool.failed = true;
    int cores = threads_max();
    const char *nt = getenv("MINIDB_EMBED_THREADS"); /* threads in all, for tests */
    if (nt && atoi(nt) > 0) cores = atoi(nt);
    if (getenv("MINIDB_THREADS") && cores > threads_max()) cores = threads_max(); /* (the whole program's limit) */
    if (cores < 2) return false;
    const char *env = getenv("MINIDB_EMBED");
    if (env && strcmp(env, "bert_f32_1thread") == 0) return false;
    int want = cores - 1;
    if (!pool.th) pool.th = xmalloc(sizeof *pool.th * (size_t)want);
    for (int i = 0; i < want; i++) {
        if (pthread_create(&pool.th[pool.n], NULL, pool_main, (void *)(uintptr_t)pool.gen) != 0) break;
        pool.n++;
    }
    if (pool.n == 0) return false;
    __atomic_store_n(&pool.started, true, __ATOMIC_RELEASE);
    pool.failed = false;
    return true;
}

/* Helpers that get to it run fn(arg); the caller runs fn(arg) too (it
 * takes whatever parts are left), then pool_wait. */
static void pool_post(void (*fn)(void *), void *arg) {
    pthread_mutex_lock(&pool.mu);
    pool.job = (PoolJob){fn, arg};
    __atomic_store_n(&pool.gen, pool.gen + 1, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&pool.cv);
    pthread_mutex_unlock(&pool.mu);
}

/* Closes the posted job (no helper enters it any more) and waits for
 * the helpers inside it: after this the job may go out of scope. */
static void pool_wait(void) {
    pthread_mutex_lock(&pool.mu);
    pool.job.fn = NULL;
    pthread_mutex_unlock(&pool.mu);
    if (spin_until(none_inside, 0)) return;
    pthread_mutex_lock(&pool.mu);
    while (!none_inside(0)) pthread_cond_wait(&pool.done, &pool.mu);
    pthread_mutex_unlock(&pool.mu);
}

/* One job at a time: the text models take their turns (embed.c), a
 * vector search only tries (pool_try_run). */
static pthread_mutex_t run_mu = PTHREAD_MUTEX_INITIALIZER;

void pool_run(void (*fn)(void *), void *arg) {
    pthread_mutex_lock(&run_mu);
    pool_post(fn, arg);
    fn(arg);
    pool_wait();
    pthread_mutex_unlock(&run_mu);
}

bool pool_try_run(void (*fn)(void *), void *arg) {
    if (pool_me || pool_nosplit || !pool_ready()) return false;
    if (pthread_mutex_trylock(&run_mu) != 0) return false;
    pool_post(fn, arg);
    fn(arg);
    pool_wait();
    pthread_mutex_unlock(&run_mu);
    return true;
}

int pool_threads(void) { return pool.n + 1; }

void pool_stop(void) {
    if (!pool.started) return;
    pthread_mutex_lock(&pool.mu);
    __atomic_store_n(&pool.quit, true, __ATOMIC_RELEASE);
    pthread_cond_broadcast(&pool.cv);
    pthread_mutex_unlock(&pool.mu);
    for (int i = 0; i < pool.n; i++) pthread_join(pool.th[i], NULL);
    free(pool.th);
    pool.th = NULL;
    pool.n = 0;
    atomic_store(&helpers, 0);
    pool.started = false;
    __atomic_store_n(&pool.quit, false, __ATOMIC_RELEASE);
}

int part_take(Parts *p, int *tried) {
    while (*tried < p->n) {
        const int k = (int)(((unsigned)pool_me + (unsigned)(*tried)++) % (unsigned)p->n);
        if (!atomic_exchange(&p->taken[k], true)) return k;
    }
    return -1;
}
