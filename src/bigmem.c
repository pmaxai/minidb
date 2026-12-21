#include "bigmem.h"

#include "util.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#ifdef __APPLE__
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif

enum { SPILL_MIN = 128 * 1024 }; /* smaller arrays stay on the heap */

static size_t used;            /* bytes counted (atomic) */
static size_t limit;           /* 0: not known yet */

/* The temporary file: pieces are cut from its end; the space of released
 * ones is given back to the disk (a hole), not used again. */
typedef struct Piece {
    void *p;
    size_t n;
    off_t at;
} Piece;

static pthread_mutex_t mu = PTHREAD_MUTEX_INITIALIZER;
static int spill_fd = -1;
static bool spill_failed;
static off_t spill_end;
static VEC(Piece) pieces;      /* sorted by address */
static size_t npieces;         /* = pieces.len (atomic) */
static char *spill_dir;

void mem_set_path(const char *db_path) {
    char *copy = xstrndup(db_path, strlen(db_path));
    pthread_mutex_lock(&mu);
    free(spill_dir);
    const char *d = dirname(copy);
    spill_dir = xstrndup(d, strlen(d));
    pthread_mutex_unlock(&mu);
    free(copy);
}

static size_t read_number(const char *path) {
    char buf[64];
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    size_t n = fread(buf, 1, sizeof buf - 1, f);
    fclose(f);
    buf[n] = 0;
    return (size_t)strtoull(buf, NULL, 10); /* ("max": 0) */
}

static size_t find_limit(void) {
    const char *s = getenv("MINIDB_MEMORY");
    if (s && *s) {
        char *end;
        double mb = strtod(s, &end);
        if (!*end && mb >= 0) return mb < 1 ? 1u << 20 : (size_t)(mb * (1 << 20));
    }
    size_t ram = (size_t)sysconf(_SC_PHYS_PAGES) * (size_t)sysconf(_SC_PAGESIZE);
    static const char *const groups[] = {"/sys/fs/cgroup/memory.max", "/sys/fs/cgroup/memory/memory.limit_in_bytes"};
    for (int i = 0; i < 2; i++) {
        size_t g = read_number(groups[i]);
        if (g && g < ram) ram = g;
    }
    return ram / 2;
}

bool mem_full(size_t n) {
    size_t lim = __atomic_load_n(&limit, __ATOMIC_RELAXED);
    if (!lim) {
        lim = find_limit();
        __atomic_store_n(&limit, lim, __ATOMIC_RELAXED);
    }
    size_t u = __atomic_load_n(&used, __ATOMIC_RELAXED);
    return u + n > lim;
}

void mem_count(ptrdiff_t n) { __atomic_add_fetch(&used, (size_t)n, __ATOMIC_RELAXED); }

size_t mem_heap_size(void *p) {
#ifdef __APPLE__
    return malloc_size(p);
#else
    return malloc_usable_size(p);
#endif
}

/* ---- the temporary file ---- */

static int open_spill(void) {
    const char *dirs[3] = {spill_dir, getenv("TMPDIR"), "/tmp"};
    for (int i = 0; i < 3; i++) {
        if (!dirs[i] || !*dirs[i]) continue;
#ifdef O_TMPFILE
        int fd = open(dirs[i], O_TMPFILE | O_RDWR | O_CLOEXEC, 0600);
        if (fd >= 0) return fd;
#endif
        size_t n = strlen(dirs[i]) + 32;
        char *name = xmalloc(n);
        snprintf(name, n, "%s/.minidb-tmp-XXXXXX", dirs[i]);
        int t = mkstemp(name);
        if (t >= 0) {
            unlink(name);
            fcntl(t, F_SETFD, FD_CLOEXEC);
        }
        free(name);
        if (t >= 0) return t;
    }
    return -1;
}

/* Room for n more bytes on the disk (touching a mapped page the disk has
 * no room for would kill the process). */
static bool grow_file(int fd, off_t at, size_t n) {
#ifdef __APPLE__
    fstore_t st = {F_ALLOCATEALL, F_PEOFPOSMODE, 0, (off_t)n, 0};
    return fcntl(fd, F_PREALLOCATE, &st) != -1 && ftruncate(fd, at + (off_t)n) == 0;
#else
    return posix_fallocate(fd, at, (off_t)n) == 0;
#endif
}

static size_t piece_at(const void *p) { /* first piece not below p */
    size_t lo = 0, hi = pieces.len;
    while (lo < hi) {
        size_t mid = (lo + hi) / 2;
        if ((uintptr_t)pieces.items[mid].p < (uintptr_t)p) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

/* Address space for n bytes aligned to align. */
static uint8_t *reserve(size_t n, size_t align) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE), room = align > page ? n + align : n;
    uint8_t *a = mmap(NULL, room, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (a == MAP_FAILED) return NULL;
    uint8_t *p = align > page ? (uint8_t *)(((uintptr_t)a + align - 1) & ~(uintptr_t)(align - 1)) : a;
    if (p > a) munmap(a, (size_t)(p - a));
    if (a + room > p + n) munmap(p + n, (size_t)(a + room - (p + n)));
    return p;
}

/* A piece of the temporary file; NULL if there can be none. */
static void *spill_alloc(size_t n, size_t align) {
    void *got = NULL;
    pthread_mutex_lock(&mu);
    if (spill_fd < 0 && !spill_failed) {
        spill_fd = open_spill();
        spill_failed = spill_fd < 0;
    }
    if (spill_fd >= 0 && grow_file(spill_fd, spill_end, n)) {
        uint8_t *p = reserve(n, align);
        if (p && mmap(p, n, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, spill_fd, spill_end) != MAP_FAILED) {
            size_t i = piece_at(p);
            vec_push(&pieces, ((Piece){0}));
            memmove(pieces.items + i + 1, pieces.items + i, sizeof(Piece) * (pieces.len - 1 - i));
            pieces.items[i] = (Piece){p, n, spill_end};
            __atomic_store_n(&npieces, pieces.len, __ATOMIC_RELEASE);
            spill_end += (off_t)n;
            got = p;
        } else if (p) {
            munmap(p, n);
        }
    }
    pthread_mutex_unlock(&mu);
    return got;
}

/* Size of the piece at p; 0: p is not in the temporary file. */
static size_t spill_size(const void *p) {
    if (!__atomic_load_n(&npieces, __ATOMIC_ACQUIRE)) return 0;
    pthread_mutex_lock(&mu);
    size_t i = piece_at(p);
    size_t n = i < pieces.len && pieces.items[i].p == p ? pieces.items[i].n : 0;
    pthread_mutex_unlock(&mu);
    return n;
}

static bool spill_free(void *p) {
    if (!__atomic_load_n(&npieces, __ATOMIC_ACQUIRE)) return false;
    pthread_mutex_lock(&mu);
    size_t i = piece_at(p);
    bool found = i < pieces.len && pieces.items[i].p == p;
    if (found) {
        Piece x = pieces.items[i];
        memmove(pieces.items + i, pieces.items + i + 1, sizeof(Piece) * (pieces.len - 1 - i));
        __atomic_store_n(&npieces, --pieces.len, __ATOMIC_RELEASE);
        munmap(x.p, x.n);
        if (!pieces.len) { /* start again from an empty file */
            if (ftruncate(spill_fd, 0) == 0) spill_end = 0;
        } else {
#ifdef FALLOC_FL_PUNCH_HOLE
            int e = fallocate(spill_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, x.at, (off_t)x.n);
            (void)e; /* (some file systems have no holes) */
#endif
        }
    }
    pthread_mutex_unlock(&mu);
    return found;
}

/* ---- arrays ---- */

/* Asks for 2 MB pages in [p, p + n): scattered reads of rows and copies
 * then seldom miss the processor's table of pages (a 1 GB table has
 * 250,000 pages of 4 KB), and there are 512 times fewer page faults. */
static void large_pages(void *p, size_t n) {
#ifdef MADV_HUGEPAGE
    const uintptr_t two = 2u << 20;
    uintptr_t a = ((uintptr_t)p + two - 1) & ~(two - 1), b = ((uintptr_t)p + n) & ~(two - 1);
    if (b > a) madvise((void *)a, b - a, MADV_HUGEPAGE); /* (only a wish) */
#else
    (void)p, (void)n;
#endif
}
enum { LARGE_ARRAY = 4 << 20 };

static size_t whole_pages(size_t n) { /* (4, 16 or 64 KB each) */
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    return (n + page - 1) / page * page;
}

void *mem_alloc(size_t n) {
    if (n >= SPILL_MIN && mem_full(n)) {
        void *p = spill_alloc(whole_pages(n), 1);
        if (p) return p;
    }
    void *p = xmalloc(n);
    if (n >= LARGE_ARRAY) large_pages(p, n);
    mem_count((ptrdiff_t)mem_heap_size(p));
    return p;
}

void *mem_realloc(void *p, size_t n) {
    if (!p) return mem_alloc(n);
    size_t old = spill_size(p);
    if (!old) {
        old = mem_heap_size(p);
        if (n < SPILL_MIN || n <= old || !mem_full(n - old)) {
            void *q = xrealloc(p, n);
            if (n >= LARGE_ARRAY && n > old) large_pages(q, n);
            mem_count((ptrdiff_t)mem_heap_size(q) - (ptrdiff_t)old);
            return q;
        }
    } else if (n <= old && n > old / 2) {
        return p;
    }
    void *q = mem_alloc(n);
    memcpy(q, p, old < n ? old : n);
    mem_free(p);
    return q;
}

void mem_free(void *p) {
    if (!p || spill_free(p)) return;
    mem_count(-(ptrdiff_t)mem_heap_size(p));
    free(p);
}

void big_vec_grow_(void **items, size_t *cap, size_t elem, size_t need) {
    if (need <= *cap) return;
    size_t nc = *cap ? *cap * 2 : 8;
    if (nc < need) nc = need;
    if (nc > SIZE_MAX / elem) die("vector too large");
    *items = mem_realloc(*items, nc * elem);
    *cap = nc;
}

void *big_alloc(size_t n, size_t align) {
    n = whole_pages(n);
    if (mem_full(n)) {
        void *p = spill_alloc(n, align);
        if (p) return p;
    }
    uint8_t *p = reserve(n, align);
    if (!p || mprotect(p, n, PROT_READ | PROT_WRITE) != 0) die("out of memory");
    large_pages(p, n);
    mem_count((ptrdiff_t)n);
    return p;
}

void big_free(void *p, size_t n) {
    if (spill_free(p)) return;
    n = whole_pages(n);
    munmap(p, n);
    mem_count(-(ptrdiff_t)n);
}
