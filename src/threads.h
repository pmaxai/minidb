#ifndef MINIDB_THREADS_H
#define MINIDB_THREADS_H

#include <stddef.h>

/* How many threads the program may use at once: MINIDB_THREADS when it
 * is set to a positive number, else the processor cores this process may
 * run on (no fixed upper limit). Read once. */
int threads_max(void);

/* Runs fn(jobs + i * job_size) for i in [0, n): job 0 on the calling
 * thread, the others on new threads (a job whose thread cannot start
 * runs on the caller). Returns when all are done. The caller owns jobs. */
void threads_run(void *jobs, size_t job_size, int n, void *(*fn)(void *));

#endif
