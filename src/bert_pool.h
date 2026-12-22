/* The helper threads of the text models (bert.c, bert8.c).
 *
 * One per further core (MINIDB_THREADS, MINIDB_EMBED_THREADS), started on
 * first use and stopped by pool_stop. A job runs on every helper and on
 * the caller at once; the work inside it is shared through an atomic
 * counter: chunks of the outputs of a big product, or whole texts of
 * bert_embed_many. Code running on a helper, or on the caller during
 * bert_embed_many, never splits products again (pool_nosplit).
 *
 * Ownership: a job's memory is the caller's and may go away when
 * pool_run returns. */
#ifndef MINIDB_BERT_POOL_H
#define MINIDB_BERT_POOL_H

#include <stdatomic.h>
#include <stdbool.h>

extern _Thread_local bool pool_nosplit;
/* This thread: 0 the caller, helpers from 1 on. */
extern _Thread_local int pool_me;

/* Starts the helpers; false when there are none to be had. */
bool pool_ready(void);
/* Helpers and the caller. */
int pool_threads(void);
/* Helpers that get to it run fn(arg); the caller runs fn(arg) too (it
 * takes whatever parts are left). Returns when all are done. */
void pool_run(void (*fn)(void *), void *arg);
/* The same when the helpers are free now and this is no helper (and not
 * inside a job); false (fn not run) otherwise. */
bool pool_try_run(void (*fn)(void *), void *arg);
void pool_stop(void);

/* The n parts of a job, for whoever comes. A thread takes the part with
 * its own number first, so that the parts of one job after the other find
 * the same numbers in its cache:
 *   int tried = 0;
 *   for (int k; (k = part_take(&parts, &tried)) >= 0;) … */
enum { PARTS_MOST = 64 };
typedef struct Parts {
    int n;
    atomic_bool taken[PARTS_MOST]; /* false at first */
} Parts;
int part_take(Parts *p, int *tried);

#endif
