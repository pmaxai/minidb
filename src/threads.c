#include "threads.h"
#include "util.h"

#include <pthread.h>
#include <sched.h>
#include <stdbool.h>
#include <stdlib.h>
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
