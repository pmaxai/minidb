#!/bin/sh
# Checks on Linux, without Apple's headers, that every source should compile
# on macOS on ARM64: clang compiles each for ARM64 with __APPLE__ defined and
# glibc's headers bent to what macOS has:
#  - types: int64_t and off_t are `long long` ("%ld" of one is an error),
#    mode_t has 16 bits …;
#  - functions, macros and headers that macOS does not have, or marks as
#    deprecated (a warning, and -Werror), are errors;
#  - what the sources use under __APPLE__ is declared.
# (Nothing is linked or run.)   tools/macos.sh [FILE.c …, default src/*.c]
set -e
cd "$(dirname "$0")/.."
command -v clang >/dev/null || { echo "skip compiling for macOS: needs clang"; exit 0; }
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
sys=$tmp/sys inc=/usr/include/$(uname -m)-linux-gnu
mkdir -p "$sys/bits" "$sys/gnu" "$sys/malloc" "$sys/mach-o" "$sys/sys"
printf '#define __WORDSIZE 64\n#define __WORDSIZE_TIME64_COMPAT32 0\n#define __SYSCALL_WORDSIZE 64\n' > "$sys/bits/wordsize.h"
: > "$sys/gnu/stubs.h"
sed '/__cleanup_fct_attribute/d' "$inc/bits/pthreadtypes-arch.h" > "$sys/bits/pthreadtypes-arch.h"
sed 's/^typedef signed long int __int64_t;/typedef signed long long int __int64_t;/
     s/^typedef unsigned long int __uint64_t;/typedef unsigned long long int __uint64_t;/' $inc/bits/types.h > "$sys/bits/types.h"
grep -q "^typedef signed long long int __int64_t" "$sys/bits/types.h" || { echo "FAIL this glibc's bits/types.h looks different"; exit 1; }
sed 's/^#define __MODE_T_TYPE.*/#define __MODE_T_TYPE __U16_TYPE/
     s/^#define __NLINK_T_TYPE.*/#define __NLINK_T_TYPE __U16_TYPE/
     s/^#define __DEV_T_TYPE.*/#define __DEV_T_TYPE __S32_TYPE/
     s/^#define __INO_T_TYPE.*/#define __INO_T_TYPE unsigned long long/
     s/^#define __OFF_T_TYPE.*/#define __OFF_T_TYPE long long/
     s/^#define __BLKCNT_T_TYPE.*/#define __BLKCNT_T_TYPE long long/
     s/^#define __BLKSIZE_T_TYPE.*/#define __BLKSIZE_T_TYPE __S32_TYPE/
     s/^#define __SUSECONDS_T_TYPE.*/#define __SUSECONDS_T_TYPE __S32_TYPE/' $inc/bits/typesizes.h > "$sys/bits/typesizes.h"
sed 's/# *define __PRI64_PREFIX.*/#define __PRI64_PREFIX "ll"/' /usr/include/inttypes.h > "$sys/inttypes.h"
sed 's/# *define INT64_C(c).*/#define INT64_C(c) c ## LL/; s/# *define UINT64_C(c).*/#define UINT64_C(c) c ## ULL/' /usr/include/stdint.h > "$sys/stdint.h"
echo '#include <stddef.h>
size_t malloc_size(const void *p);' > "$sys/malloc/malloc.h"
echo '#include <stddef.h>
int sysctlbyname(const char *name, void *oldp, size_t *oldlenp, void *newp, size_t newlen);' > "$sys/sys/sysctl.h"
echo '#include <stdint.h>
int _NSGetExecutablePath(char *buf, uint32_t *bufsize);' > "$sys/mach-o/dyld.h"
for h in malloc.h endian.h byteswap.h error.h sys/auxv.h sys/epoll.h sys/eventfd.h sys/prctl.h sys/sendfile.h sys/sysinfo.h \
         sys/timerfd.h sys/signalfd.h sys/inotify.h sys/vfs.h asm/hwcap.h linux/futex.h linux/fs.h; do
    mkdir -p "$(dirname "$tmp/no/$h")" "$(dirname "$sys/$h")"
    printf '#ifdef MAC_SOURCES\n#error "macOS has no <%s>"\n#else\n#include_next <%s>\n#endif\n' "$h" "$h" > "$sys/$h"
done
cat > "$tmp/mac.h" <<'H'
/* All the system's headers first, then what macOS lacks is taken away
 * (what the sources may name as they like there goes out of the way). */
#define splice linux_splice
#include <arm_neon.h>
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <inttypes.h>
#include <libgen.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#define MAC_SOURCES 1
#undef splice
#undef CPU_COUNT
#undef CPU_ISSET
#undef CPU_SET
#undef CPU_ZERO
#undef CLOCK_BOOTTIME
#undef CLOCK_MONOTONIC_COARSE
#undef CLOCK_REALTIME_COARSE
#undef FALLOC_FL_KEEP_SIZE
#undef FALLOC_FL_PUNCH_HOLE
#undef EFD_CLOEXEC
#undef SOCK_CLOEXEC
#undef SOCK_NONBLOCK
#undef F_SETPIPE_SZ
#undef F_GETPIPE_SZ
#undef MADV_HUGEPAGE
#undef MADV_NOHUGEPAGE
#undef MADV_POPULATE_READ
#undef MADV_POPULATE_WRITE
#undef MADV_REMOVE
#undef MADV_DONTDUMP
#undef MADV_COLD
#undef MAP_FIXED_NOREPLACE
#undef MAP_HUGETLB
#undef MAP_POPULATE
#undef MREMAP_MAYMOVE
#undef O_DIRECT
#undef O_LARGEFILE
#undef O_PATH
#undef O_TMPFILE
#undef POLLRDHUP
#undef POSIX_FADV_DONTNEED
#undef POSIX_FADV_RANDOM
#undef POSIX_FADV_SEQUENTIAL
#undef POSIX_FADV_WILLNEED
#undef RUSAGE_THREAD
#undef SO_PEERCRED
#undef TCP_CORK
#undef TCP_QUICKACK
#undef _SC_AVPHYS_PAGES
#undef st_atim
#undef st_ctim
#undef st_mtim
#define F_ALLOCATEALL 4
#define F_FULLFSYNC 51
#define F_PEOFPOSMODE 3
#define F_PREALLOCATE 42
typedef struct fstore {
    unsigned int fst_flags;
    int fst_posmode;
    off_t fst_offset, fst_length, fst_bytesalloc;
} fstore_t;
/* missing there */
#pragma GCC poison accept4 canonicalize_file_name clock_nanosleep copy_file_range cpu_set_t
#pragma GCC poison environ eventfd explicit_bzero fallocate fallocate64 fdatasync fopen64 fopencookie get_nprocs getauxval
#pragma GCC poison gettid lseek64 mallinfo mallopt malloc_trim malloc_usable_size memfd_create mempcpy memrchr mremap off64_t pipe2
#pragma GCC poison posix_fadvise posix_fallocate pow10 ppoll prctl pread64 program_invocation_name program_invocation_short_name
#pragma GCC poison pthread_barrier_init pthread_barrier_t pthread_barrier_wait pthread_condattr_setclock pthread_mutex_timedlock
#pragma GCC poison pthread_rwlock_timedrdlock pthread_setaffinity_np pthread_spin_init pthread_spin_lock pthread_spinlock_t
#pragma GCC poison pthread_timedjoin_np pthread_tryjoin_np qsort_r rawmemchr reallocarray recvmmsg sched_getaffinity sched_getcpu
#pragma GCC poison sched_setaffinity secure_getenv sem_timedwait sendmmsg sincos sincosf strchrnul strerror_r sync_file_range
#pragma GCC poison syncfs sysinfo sigtimedwait sigwaitinfo sigqueue timer_create versionsort
/* deprecated there */
#pragma GCC poison sprintf vsprintf tmpnam tempnam mktemp vfork syscall sem_init sem_destroy daemon
H
bad=0
[ $# -gt 0 ] || set -- src/*.c
for f in "$@"; do
    clang --target=aarch64-linux-gnu -isystem "$sys" -isystem $inc -U__linux__ -U__linux -Ulinux -U__gnu_linux__ -D__APPLE__=1 -include "$tmp/mac.h" -std=c17 -D_GNU_SOURCE -Wall -Wextra -Werror \
        -Isrc -O1 -march=armv8.5-a+dotprod -c -o "$tmp/x.o" "$f" || bad=1
done
[ $bad = 0 ] && echo "ok   all sources ($#) should compile for macOS"
exit $bad
