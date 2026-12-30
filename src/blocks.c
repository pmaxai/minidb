#include "blocks.h"

#include <pthread.h>
#include <sched.h>
#include <stdlib.h>

#include "threads.h"
#include "util.h"

enum { MOST_THREADS = 15 };

struct Blocks {
    BlockRead read;
    void *ud;
    int slots, nthreads;
    uint64_t to;
    uint64_t next;     /* (atomic) the first block that nobody has begun */
    uint64_t taken;    /* (atomic) the blocks before this one are not used any more */
    uint64_t asked;    /* the caller's next one */
    uint64_t *done;    /* (atomic) per slot: 1 + the block that it has */
    bool *failed;      /* … it could not be read (told before done) */
    bool stop;         /* (atomic) */
    int waiting;       /* (atomic) threads that wait for a slot */
    pthread_mutex_t mu;
    pthread_cond_t room;
    pthread_t thread[MOST_THREADS];
};

static bool has_room(Blocks *b, uint64_t block) { return block < __atomic_load_n(&b->taken, __ATOMIC_ACQUIRE) + (uint64_t)b->slots; }

/* Begins a block and reads it: 1; 0: there is no slot free, -1: there are no more. */
static int read_one(Blocks *b) {
    uint64_t block = __atomic_load_n(&b->next, __ATOMIC_RELAXED);
    do {
        if (block >= b->to) return -1;
        if (!has_room(b, block)) return 0;
    } while (!__atomic_compare_exchange_n(&b->next, &block, block + 1, true, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED));
    const int slot = (int)(block % (uint64_t)b->slots);
    b->failed[slot] = !b->read(b->ud, slot, block);
    __atomic_store_n(&b->done[slot], block + 1, __ATOMIC_RELEASE);
    return 1;
}

static bool stopped(Blocks *b) { return __atomic_load_n(&b->stop, __ATOMIC_ACQUIRE); }

static void *run(void *arg) {
    Blocks *b = arg;
    while (!stopped(b)) {
        const int did = read_one(b);
        if (did < 0) break;
        if (did) continue;
        pthread_mutex_lock(&b->mu);
        __atomic_add_fetch(&b->waiting, 1, __ATOMIC_SEQ_CST);
        while (!stopped(b) && __atomic_load_n(&b->next, __ATOMIC_SEQ_CST) < b->to && __atomic_load_n(&b->next, __ATOMIC_SEQ_CST) >= __atomic_load_n(&b->taken, __ATOMIC_SEQ_CST) + (uint64_t)b->slots) {
            pthread_cond_wait(&b->room, &b->mu);
        }
        __atomic_sub_fetch(&b->waiting, 1, __ATOMIC_SEQ_CST);
        pthread_mutex_unlock(&b->mu);
    }
    return NULL;
}

Blocks *blocks_begin(uint64_t from, uint64_t to, int slots, int threads, BlockRead read, void *ud) {
    Blocks *b = xcalloc(1, sizeof *b);
    b->read = read;
    b->ud = ud;
    b->slots = slots;
    b->to = to;
    b->next = b->taken = b->asked = from;
    b->done = xcalloc((size_t)slots, sizeof *b->done);
    b->failed = xcalloc((size_t)slots, sizeof *b->failed);
    pthread_mutex_init(&b->mu, NULL);
    pthread_cond_init(&b->room, NULL);
    for (int i = 0; i < threads && i < MOST_THREADS && i < slots - 1; i++) {
        if (pthread_create(&b->thread[b->nthreads], NULL, run, b) != 0) break;
        b->nthreads++;
    }
    return b;
}

static void wake(Blocks *b) {
    pthread_mutex_lock(&b->mu);
    pthread_cond_broadcast(&b->room);
    pthread_mutex_unlock(&b->mu);
}

int blocks_next(Blocks *b) {
    enum { SPINS = 200 };
    const uint64_t block = b->asked;
    if (block >= b->to) return -1;
    b->asked++;
    __atomic_store_n(&b->taken, block, __ATOMIC_SEQ_CST); /* (the one before it is free now) */
    /* (half of the slots at a time: a thread that is woken finds something to do) */
    if (b->nthreads && block % ((uint64_t)b->slots / 2 + 1) == 0 && __atomic_load_n(&b->waiting, __ATOMIC_SEQ_CST)) wake(b);
    const int slot = (int)(block % (uint64_t)b->slots);
    for (int spins = 0; __atomic_load_n(&b->done[slot], __ATOMIC_ACQUIRE) != block + 1;) {
        if (read_one(b) > 0) continue;
        if (++spins > SPINS) sched_yield();
        else cpu_relax();
    }
    return b->failed[slot] ? -2 : slot;
}

void blocks_end(Blocks *b) {
    if (!b) return;
    __atomic_store_n(&b->stop, true, __ATOMIC_SEQ_CST);
    wake(b);
    for (int i = 0; i < b->nthreads; i++) pthread_join(b->thread[i], NULL);
    pthread_cond_destroy(&b->room);
    pthread_mutex_destroy(&b->mu);
    free(b->done);
    free(b->failed);
    free(b);
}
