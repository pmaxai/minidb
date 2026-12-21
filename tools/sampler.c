/* A small sampling profiler for machines without perf: a library that
 * notes, every millisecond of processor time (all threads), where the
 * program is and who called it. tools/samples.py builds it, runs a program
 * with it and prints the report. */
#define _GNU_SOURCE
#include <dlfcn.h>
#include <execinfo.h>
#include <link.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <ucontext.h>

enum { MOST = 200000, DEPTH = 5 };
static void *samples[MOST][DEPTH];
static int count;
static uintptr_t base; /* where the program itself lies */

static void on_tick(int sig, siginfo_t *info, void *context) {
    (void)sig, (void)info;
    const int k = __atomic_fetch_add(&count, 1, __ATOMIC_RELAXED);
    if (k >= MOST) return;
    void *stack[DEPTH + 4];
    const int depth = backtrace(stack, DEPTH + 4); /* (this function, the signal's return, the place itself) */
#if defined(__x86_64__)
    samples[k][0] = (void *)((ucontext_t *)context)->uc_mcontext.gregs[REG_RIP];
#elif defined(__aarch64__)
    samples[k][0] = (void *)((ucontext_t *)context)->uc_mcontext.pc;
#else
    samples[k][0] = depth > 2 ? stack[2] : NULL;
#endif
    for (int j = 1; j < DEPTH; j++) samples[k][j] = 2 + j < depth ? stack[2 + j] : NULL;
}

static int first_object(struct dl_phdr_info *info, size_t size, void *unused) {
    (void)size, (void)unused;
    base = info->dlpi_addr;
    return 1;
}

static void timer(int microseconds) {
    setitimer(ITIMER_PROF, &(struct itimerval){{0, microseconds}, {0, microseconds}}, NULL);
}

__attribute__((constructor)) static void begin(void) {
    dl_iterate_phdr(first_object, NULL);
    void *warm[4];
    backtrace(warm, 4); /* (loads what it needs outside the handler) */
    sigaction(SIGPROF, &(struct sigaction){.sa_sigaction = on_tick, .sa_flags = SA_SIGINFO | SA_RESTART}, NULL);
    timer(1000);
}

/* A line per sample: addresses within the program, name:function in
 * libraries, the place first, then its callers. */
__attribute__((destructor)) static void end(void) {
    timer(0);
    const char *path = getenv("SAMPLES_OUT");
    FILE *f = path ? fopen(path, "w") : NULL;
    if (!f) return;
    for (int i = 0; i < count && i < MOST; i++) {
        for (int j = 0; j < DEPTH; j++) {
            void *p = samples[i][j];
            Dl_info d;
            if (!p) continue;
            if (dladdr(p, &d) && (uintptr_t)d.dli_fbase != base) {
                const char *slash = strrchr(d.dli_fname, '/');
                fprintf(f, "%s:%s ", slash ? slash + 1 : d.dli_fname, d.dli_sname ? d.dli_sname : "?");
            } else {
                fprintf(f, "0x%lx ", (unsigned long)((uintptr_t)p - base - (j ? 1 : 0)));
            }
        }
        fputc('\n', f);
    }
    fclose(f);
}
