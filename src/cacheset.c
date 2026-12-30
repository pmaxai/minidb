#include "cacheset.h"

#include "colcache.h"
#include "fts_index.h"
#include "ivf.h"
#include "vcache.h"

#include <string.h>

/* The sets this thread's statement holds, and those it does without. */
typedef struct Held {
    CacheSet *cs;
    bool denied;
} Held;

static _Thread_local VEC(Held) held;

/* Guards Table.caches being made (versions of a table may be read by
 * several threads) . */
static pthread_mutex_t make_mu = PTHREAD_MUTEX_INITIALIZER;

static CacheSet *set_of(Table *t) {
    CacheSet *cs = __atomic_load_n(&t->caches, __ATOMIC_ACQUIRE);
    if (cs) return cs;
    pthread_mutex_lock(&make_mu);
    cs = t->caches;
    if (!cs) {
        cs = xcalloc(1, sizeof *cs);
        cs->refs = 1;
        pthread_mutex_init(&cs->mu, NULL);
        pthread_cond_init(&cs->free_cv, NULL);
        pthread_mutexattr_t at;
        pthread_mutexattr_init(&at);
        pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
        pthread_mutex_init(&cs->build, &at);
        pthread_mutexattr_destroy(&at);
        __atomic_store_n(&t->caches, cs, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&make_mu);
    return cs;
}

static Held *find_held(const CacheSet *cs) {
    for (size_t i = 0; i < held.len; i++) {
        if (held.items[i].cs == cs) return &held.items[i];
    }
    return NULL;
}

static bool holds_any(void) {
    for (size_t i = 0; i < held.len; i++) {
        if (!held.items[i].denied) return true;
    }
    return false;
}

CacheSet *cache_use(const Table *ct) {
    Table *t = (Table *)ct; /* (the set is made on first use) */
    CacheSet *cs = set_of(t);
    Held *h = find_held(cs);
    if (h && h->denied) return NULL;
    if (h) {
        if (__atomic_load_n(&cs->version, __ATOMIC_RELAXED) == t->version) return cs;
        /* the statement changed the table: goes on alone, or without */
        pthread_mutex_lock(&cs->mu);
        bool alone = cs->holders == 1;
        if (alone) __atomic_store_n(&cs->version, t->version, __ATOMIC_RELAXED);
        pthread_mutex_unlock(&cs->mu);
        return alone ? cs : NULL;
    }
    bool ok = true;
    pthread_mutex_lock(&cs->mu);
    while (cs->holders && cs->version != t->version) {
        if (holds_any()) { /* (waiting could go round in a circle) */
            ok = false;
            break;
        }
        pthread_cond_wait(&cs->free_cv, &cs->mu);
    }
    if (ok) {
        __atomic_store_n(&cs->version, t->version, __ATOMIC_RELAXED);
        cs->holders++;
    }
    pthread_mutex_unlock(&cs->mu);
    __atomic_add_fetch(&cs->refs, 1, __ATOMIC_RELAXED);
    vec_push(&held, ((Held){cs, !ok}));
    return ok ? cs : NULL;
}

CacheSet *cache_of(const Table *t) { return set_of((Table *)t); }

CacheSet *cache_peek(const Table *t) {
    return __atomic_load_n(&t->caches, __ATOMIC_ACQUIRE) ? cache_use(t) : NULL;
}

size_t cache_held(void) { return held.len; }

void cache_end_to(size_t n) {
    while (held.len > n) {
        Held h = held.items[--held.len];
        if (!h.denied) {
            struct Ivf **old = NULL;
            struct ColCache *copies = NULL;
            size_t nold = 0;
            pthread_mutex_lock(&h.cs->mu);
            if (--h.cs->holders == 0) {
                old = h.cs->retired.items;
                nold = h.cs->retired.len;
                memset(&h.cs->retired, 0, sizeof h.cs->retired);
                copies = h.cs->retired_copies;
                h.cs->retired_copies = NULL;
                pthread_cond_broadcast(&h.cs->free_cv);
            }
            pthread_mutex_unlock(&h.cs->mu);
            for (size_t i = 0; i < nold; i++) ivf_free(old[i]);
            free(old);
            colcache_free_all(copies);
        }
        cacheset_release(h.cs);
    }
}

void cache_end(void) {
    cache_end_to(0);
    vec_free(&held);
}

struct Ivf **cache_ivf(CacheSet *cs, uint64_t seq) {
    for (size_t i = 0; i < cs->ivf.len; i++) {
        if (cs->ivf.items[i]->seq == seq) return &cs->ivf.items[i]->ivf;
    }
    IvfSlot *s = xcalloc(1, sizeof *s);
    s->seq = seq;
    vec_push(&cs->ivf, s);
    return &s->ivf;
}

void cache_retire(CacheSet *cs, struct Ivf *ix) {
    if (!ix) return;
    pthread_mutex_lock(&cs->mu);
    vec_push(&cs->retired, ix);
    pthread_mutex_unlock(&cs->mu);
}

void cache_retire_copy(CacheSet *cs, struct ColCache *c) {
    pthread_mutex_lock(&cs->mu);
    cs->retired_copies = colcache_joined(c, cs->retired_copies);
    pthread_mutex_unlock(&cs->mu);
}

void cache_searched(Table *t) {
    CacheSet *cs = set_of(t);
    if (!__atomic_load_n(&cs->searched, __ATOMIC_RELAXED)) __atomic_store_n(&cs->searched, 1, __ATOMIC_RELAXED);
}

CacheSet *cacheset_share(Table *t) {
    CacheSet *cs = set_of(t);
    __atomic_add_fetch(&cs->refs, 1, __ATOMIC_RELAXED);
    return cs;
}

void cacheset_release(CacheSet *cs) {
    if (!cs || __atomic_sub_fetch(&cs->refs, 1, __ATOMIC_ACQ_REL) > 0) return;
    vcache_free_all(cs->vcache);
    colcache_free_all(cs->colcache);
    colcache_free_all(cs->retired_copies);
    free(cs->computed_seen);
    key_orders_free(cs->orders);
    fts_index_free(cs->fts);
    for (size_t i = 0; i < cs->ivf.len; i++) {
        ivf_free(cs->ivf.items[i]->ivf);
        free(cs->ivf.items[i]);
    }
    vec_free(&cs->ivf);
    for (size_t i = 0; i < cs->retired.len; i++) ivf_free(cs->retired.items[i]);
    vec_free(&cs->retired);
    pthread_mutex_destroy(&cs->mu);
    pthread_mutex_destroy(&cs->build);
    pthread_cond_destroy(&cs->free_cv);
    free(cs);
}
