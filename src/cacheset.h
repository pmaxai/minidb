/* What is made from a table's rows and kept: int8 copies of vectors
 * (vcache.h), column copies (colcache.h), the keyword index (fts_index.h)
 * and vector index data (ivf.h). Each of these brings itself up to date
 * with a Table when it is asked for (it compares Table.version, then Row
 * pointers), so one set serves all versions of a table one after the
 * other: a transaction's copy, the committed one after ROLLBACK, the one
 * another connection committed.
 *
 * Several threads: a statement holds the set at one version while it uses
 * it (cache_use, let go by cache_end when the statement ends); statements
 * at the same version share it, one that needs another version waits until
 * they are done. A statement that would have to wait while it holds
 * another table's set does without instead (cache_use returns NULL; every
 * user has a way to compute the answer from the rows). What is built or
 * brought up to date on the way is guarded by the build lock
 * (cache_build_lock), which one thread may take several times.
 *
 * Ownership: versions of a table hold references (cacheset_share,
 * cacheset_release); the last one frees the set and all in it. */
#ifndef MINIDB_CACHESET_H
#define MINIDB_CACHESET_H

#include <pthread.h>
#include <stdbool.h>

#include "catalog.h"
#include "threads.h"

struct Ivf;
struct ColCache;

typedef struct IvfSlot {
    uint64_t seq; /* the vector index's creation number */
    struct Ivf *ivf;
} IvfSlot;

typedef struct CacheSet {
    int refs;
    pthread_mutex_t mu;     /* version, holders */
    pthread_cond_t free_cv; /* holders became 0 */
    pthread_mutex_t build;  /* recursive */
    uint64_t version;       /* Table.version the holders use it at */
    int holders;
    int searched;           /* there were searches through an index in the file (atomic) */
    struct VCache *vcache;
    struct ColCache *colcache;
    struct ComputedSeen *computed_seen; /* computed.c: expressions that may be worth a copy, */
    int ncomputed;                      /* copies of them made so far (atomic), */
    uint64_t computed_uses;             /* … asked for so often */
    struct FtsIndex *fts;
    struct KeyOrders *orders; /* keyorder.c: small tables' rows in the order of their indexes (build) */
    VEC(IvfSlot *) ivf;
    VEC(struct Ivf *) retired; /* cache_retire (mu) */
    struct ColCache *retired_copies; /* cache_retire_copy (mu) */
} CacheSet;

/* t's set for the rest of the statement; NULL = do without. */
CacheSet *cache_use(const Table *t);
/* The statement is over: lets go of the sets this thread holds. */
void cache_end(void);
/* A statement inside another: how many are held; those held since go. */
size_t cache_held(void);
void cache_end_to(size_t n);
/* t's set without holding it: for what is guarded by the build lock alone. */
CacheSet *cache_of(const Table *t);
/* The set if it has been made (cache_use would return it), for uses that
 * must not make one; does not wait. */
CacheSet *cache_peek(const Table *t);

static inline void cache_build_lock(CacheSet *cs) { threads_lock(&cs->build); }
static inline bool cache_build_trylock(CacheSet *cs) { return pthread_mutex_trylock(&cs->build) == 0; }
static inline void cache_build_unlock(CacheSet *cs) { pthread_mutex_unlock(&cs->build); }

/* The place for the data of vector index seq (made if new). Build lock
 * held. Freeing the data of an index that was dropped is left to the set. */
struct Ivf **cache_ivf(CacheSet *cs, uint64_t seq);

/* ix, which was in one of those places and is replaced or no longer wanted:
 * others at the same version may be searching it, so it is freed when no
 * statement holds the set. */
void cache_retire(CacheSet *cs, struct Ivf *ix);
/* The same for a column copy, which is no longer in the set's list. */
void cache_retire_copy(CacheSet *cs, struct ColCache *c);

/* An index in the file served a search in t (CacheSet.searched). */
void cache_searched(Table *t);

/* t's set for another version of t. */
CacheSet *cacheset_share(Table *t);
void cacheset_release(CacheSet *cs);

/* keyorder.c */
void key_orders_free(struct KeyOrders *o);

#endif
