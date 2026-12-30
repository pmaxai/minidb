#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

_Noreturn void die(const char *msg) {
    fprintf(stderr, "minidb: fatal: %s\n", msg);
    abort();
}

void large_pages(void *p, size_t n) {
#ifdef MADV_HUGEPAGE
    const uintptr_t two = 2u << 20;
    uintptr_t a = ((uintptr_t)p + two - 1) & ~(two - 1), b = ((uintptr_t)p + n) & ~(two - 1);
    if (b > a) madvise((void *)a, b - a, MADV_HUGEPAGE); /* (only a wish) */
#else
    (void)p, (void)n;
#endif
}

void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory");
    if (n >= LARGE_ARRAY) large_pages(p, n);
    return p;
}

void *xcalloc(size_t n, size_t size) {
    void *p = calloc(n ? n : 1, size ? size : 1);
    if (!p) die("out of memory");
    if (n >= LARGE_ARRAY / (size ? size : 1)) large_pages(p, n * size);
    return p;
}

void *xaligned(size_t n, int zero) {
    n = (n ? n : 1) + 63 - ((n ? n : 1) + 63) % 64; /* aligned_alloc wants a multiple of the alignment */
    void *p = aligned_alloc(64, n);
    if (!p) die("out of memory");
    if (zero) memset(p, 0, n);
    return p;
}

void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) die("out of memory");
    if (n >= LARGE_ARRAY) large_pages(q, n);
    return q;
}

char *xstrndup(const char *s, size_t n) {
    char *p = xmalloc(n + 1);
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

void vec_grow_(void **items, size_t *cap, size_t elem, size_t need) {
    if (need <= *cap) return;
    size_t nc = *cap ? *cap * 2 : 8;
    while (nc < need) nc *= 2;
    if (nc > SIZE_MAX / elem) die("vector too large");
    *items = xrealloc(*items, nc * elem);
    *cap = nc;
}

int ascii_casecmp_n(const char *a, size_t an, const char *b, size_t bn) {
    size_t n = an < bn ? an : bn;
    for (size_t i = 0; i < n; i++) {
        int ca = ascii_lower((unsigned char)a[i]);
        int cb = ascii_lower((unsigned char)b[i]);
        if (ca != cb) return ca - cb;
    }
    return an < bn ? -1 : (an > bn ? 1 : 0);
}

int name_distance(const char *a, const char *b, int max) {
    const size_t an = strlen(a), bn = strlen(b);
    if (an > 63 || bn > 63) return max + 1;
    int rows[3][64], *prev = rows[0], *row = rows[1], *before = rows[2]; /* (before: two letters of a ago) */
    int least = 0;
    for (size_t j = 0; j <= bn; j++) prev[j] = (int)j;
    for (size_t i = 1; i <= an; i++) {
        const int x = ascii_lower((unsigned char)a[i - 1]), wasleast = least;
        least = row[0] = (int)i;
        for (size_t j = 1; j <= bn; j++) {
            const int y = ascii_lower((unsigned char)b[j - 1]);
            int v = prev[j - 1] + (x != y);
            if (prev[j] + 1 < v) v = prev[j] + 1;
            if (row[j - 1] + 1 < v) v = row[j - 1] + 1;
            if (i > 1 && j > 1 && x != y && x == ascii_lower((unsigned char)b[j - 2]) && y == ascii_lower((unsigned char)a[i - 2]) && before[j - 2] + 1 < v) {
                v = before[j - 2] + 1; /* two letters that changed places */
            }
            row[j] = v;
            if (v < least) least = v;
        }
        if (least > max && wasleast >= max) return max + 1;
        int *t = before;
        before = prev, prev = row, row = t;
    }
    return prev[bn] <= max ? prev[bn] : max + 1;
}

char *read_whole_file(const char *path, size_t *len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    struct stat st;
    char *buf = NULL;
    size_t cap = 0, n = 0;
    if (fstat(fileno(f), &st) == 0 && st.st_size > 0 && st.st_size < PTRDIFF_MAX / 2) {
        cap = (size_t)st.st_size + 4096 + 1; /* (at the end there is room, so that nothing moves) */
        buf = xmalloc(cap);
    }
    for (;;) {
        if (cap - n < 4096) {
            cap = cap ? cap * 2 : 8192;
            buf = xrealloc(buf, cap);
        }
        size_t r = fread(buf + n, 1, cap - n - 1, f);
        n += r;
        if (r == 0) break;
    }
    fclose(f);
    buf[n] = 0;
    if (len) *len = n;
    return buf;
}

/* Sorts by the bits of a number's distance from the lowest one, the last ones
 * first: for each width of numbers one function (lists that are sorted
 * already, and short ones, are left to simpler ways). */
enum { SORT_FEW = 128, SORT_BITS = 11, SORT_SLOTS = 1 << SORT_BITS };
#define SORT_BY_BITS(NAME, T, U)                                                                           \
    static int NAME##_order(const void *a, const void *b) {                                                \
        const T x = *(const T *)a, y = *(const T *)b;                                                      \
        return (x > y) - (x < y);                                                                          \
    }                                                                                                      \
    void NAME(T *v, size_t n) {                                                                            \
        size_t i = 1;                                                                                      \
        while (i < n && v[i - 1] <= v[i]) i++;                                                             \
        if (i >= n) return;                                                                                \
        if (n < SORT_FEW) {                                                                                \
            qsort(v, n, sizeof *v, NAME##_order);                                                          \
            return;                                                                                        \
        }                                                                                                  \
        T lo = v[0], hi = v[0];                                                                            \
        for (i = 1; i < n; i++) {                                                                          \
            lo = v[i] < lo ? v[i] : lo;                                                                    \
            hi = v[i] > hi ? v[i] : hi;                                                                    \
        }                                                                                                  \
        const U span = (U)hi - (U)lo;                                                                      \
        T *more = xmalloc(sizeof *more * n), *from = v, *to = more;                                        \
        for (unsigned shift = 0; shift < sizeof(T) * 8 && span >> shift; shift += SORT_BITS) {             \
            size_t at[SORT_SLOTS + 1] = {0};                                                               \
            for (i = 0; i < n; i++) at[1 + (((U)from[i] - (U)lo) >> shift & (SORT_SLOTS - 1))]++;          \
            for (i = 1; i <= SORT_SLOTS; i++) at[i] += at[i - 1];                                          \
            for (i = 0; i < n; i++) to[at[((U)from[i] - (U)lo) >> shift & (SORT_SLOTS - 1)]++] = from[i];  \
            T *t = from;                                                                                   \
            from = to;                                                                                     \
            to = t;                                                                                        \
        }                                                                                                  \
        if (from != v) memcpy(v, from, sizeof *v * n);                                                     \
        free(more);                                                                                        \
    }
SORT_BY_BITS(ints_sort, int64_t, uint64_t)
SORT_BY_BITS(u32_sort, uint32_t, uint32_t)

static _Thread_local int (*sort_cmp)(const void *, const void *, void *);
static _Thread_local void *sort_ctx;

static int sort_trampoline(const void *a, const void *b) { return sort_cmp(a, b, sort_ctx); }

void sort_with(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *, void *), void *ctx) {
    int (*old_cmp)(const void *, const void *, void *) = sort_cmp; /* (a comparator that sorts too) */
    void *old_ctx = sort_ctx;
    sort_cmp = cmp;
    sort_ctx = ctx;
    qsort(base, n, size, sort_trampoline);
    sort_cmp = old_cmp;
    sort_ctx = old_ctx;
}

int file_sync(int fd) {
#ifdef __APPLE__
    if (fcntl(fd, F_FULLFSYNC) == 0) return 0; /* (fsync alone does not reach the disk there) */
    return fsync(fd);
#else
    return fdatasync(fd);
#endif
}
