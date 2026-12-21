#define _GNU_SOURCE
#include <execinfo.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/time.h>
#include <ucontext.h>
#include <dlfcn.h>
#include <unistd.h>
#include <link.h>
enum { MAX = 200000, D = 5 };
static void *st[MAX][D]; static int n; static uintptr_t base;
static void on(int s, siginfo_t *i, void *u) { (void)s;(void)i; int k = __atomic_fetch_add(&n, 1, __ATOMIC_RELAXED); if (k >= MAX) return;
  void *b[D + 4]; int m = backtrace(b, D + 4); st[k][0] = (void *)((ucontext_t *)u)->uc_mcontext.gregs[REG_RIP]; for (int j = 1; j < D; j++) st[k][j] = 2 + j < m ? b[2 + j] : 0; }
static int cb(struct dl_phdr_info *i, size_t z, void *d) { (void)z;(void)d; if (!i->dlpi_name[0]) { base = i->dlpi_addr; return 1; } return 0; }
__attribute__((constructor)) static void init(void) { dl_iterate_phdr(cb, 0); void *b[4]; backtrace(b, 4);
  struct sigaction a = {.sa_sigaction = on, .sa_flags = SA_SIGINFO | SA_RESTART}; sigaction(SIGPROF, &a, 0); struct itimerval t = {{0, 1000}, {0, 1000}}; setitimer(ITIMER_PROF, &t, 0); }
__attribute__((destructor)) static void fini(void) { struct itimerval t = {{0,0},{0,0}}; setitimer(ITIMER_PROF, &t, 0); FILE *f = fopen("/tmp/sb/samp/out.txt", "w"); int m = n < MAX ? n : MAX;
  for (int i = 0; i < m; i++) { for (int j = 0; j < D; j++) { Dl_info d; void *p = st[i][j]; if (!p) continue; if (dladdr(p, &d) && d.dli_fbase != (void *)base && (uintptr_t)d.dli_fbase != base) fprintf(f, "%s:%s ", strrchr(d.dli_fname, '/') ? strrchr(d.dli_fname, '/') + 1 : d.dli_fname, d.dli_sname ? d.dli_sname : "?"); else fprintf(f, "0x%lx ", (uintptr_t)p - base - (j ? 1 : 0)); } fprintf(f, "\n"); } fclose(f); }
