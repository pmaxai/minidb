/* Small helpers shared by all modules: checked allocation, fatal errors,
 * and a type-generic growable array (Vec).
 *
 * Ownership: xmalloc/xrealloc memory is owned by the caller and released
 * with free(). A Vec owns its items buffer; vec_free() releases it. */
#ifndef MINIDB_UTIL_H
#define MINIDB_UTIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

/* So many rows make something worth its while. tools/few_rows.sh builds with
 * these numbers small: then the tests' tables of a few rows go through what
 * is done for larger ones, too. */
#ifdef FROM_FEW_ROWS
#define ROWS_FROM(n) ((n) < 4 ? (n) : 4)
#else
#define ROWS_FROM(n) (n)
#endif

_Noreturn void die(const char *msg);
void *xmalloc(size_t n);
/* Asks for 2 MB pages in [p, p + n): scattered reads of rows and copies
 * then seldom miss the processor's table of pages (a 1 GB table has
 * 250,000 pages of 4 KB), and there are 512 times fewer page faults. xmalloc
 * and its like do so for LARGE_ARRAY bytes and more. */
void large_pages(void *p, size_t n);
enum { LARGE_ARRAY = 4 << 20 };
/* Ascending (one that is sorted already costs next to nothing). */
void ints_sort(int64_t *v, size_t n);
void u32_sort(uint32_t *v, size_t n);
/* qsort with a context argument for cmp (glibc's qsort_r order of
 * arguments; macOS's qsort_r differs, so this one is portable). */
void sort_with(void *base, size_t n, size_t size, int (*cmp)(const void *, const void *, void *), void *ctx);
/* Makes written file data durable (fdatasync; F_FULLFSYNC on macOS);
 * 0 on success. */
int file_sync(int fd);
void *xcalloc(size_t n, size_t size);
void *xrealloc(void *p, size_t n);
/* n bytes starting on a 64-byte boundary (a cache line), zeroed if zero
 * is set; released with free(). For buffers read in whole cache lines. */
void *xaligned(size_t n, int zero);
char *xstrndup(const char *s, size_t n);
/* Whole file as a malloc'd NUL-terminated buffer (length in *len), or
 * NULL if it can't be read. */
char *read_whole_file(const char *path, size_t *len);

/* Growable array of any element type:
 *   VEC(int) v = {0}; vec_push(&v, 3); v.items[0]; vec_free(&v); */
#define VEC(T) struct { T *items; size_t len; size_t cap; }

void vec_grow_(void **items, size_t *cap, size_t elem, size_t need);

#define vec_reserve(v, n) \
    vec_grow_((void **)&(v)->items, &(v)->cap, sizeof(*(v)->items), (n))
#define vec_push(v, x) \
    do { \
        vec_reserve((v), (v)->len + 1); \
        (v)->items[(v)->len++] = (x); \
    } while (0)
#define vec_pop(v) ((v)->items[--(v)->len])
#define vec_clear(v) ((v)->len = 0)
#define vec_free(v) \
    do { \
        free((v)->items); \
        (v)->items = NULL; \
        (v)->len = (v)->cap = 0; \
    } while (0)

/* Case-insensitive comparison for ASCII letters only (SQL keywords, names). */
int ascii_casecmp_n(const char *a, size_t an, const char *b, size_t bn);
/* Case-insensitive edit distance (insert, delete, substitute, swap two
 * neighbours), capped at
 * max + 1 (names longer than 63 bytes count as far apart). */
int name_distance(const char *a, const char *b, int max);
/* −1, 0 or 1: a is less than b, equal, greater. (Not (a > b) − (a < b) where
 * it may be inlined and compared with 0: gcc 13.3 at -O1 makes a signed
 * comparison of unsigned numbers of that on ARM64.) */
static inline int order_u64(uint64_t a, uint64_t b) { return a < b ? -1 : a > b; }

/* v % c (C's sign rule, as SQL's %) for c > 0, rc = 1.0 / c: a multiply
 * by the reciprocal and one correction instead of a 64-bit divide, where
 * |v| < 2^52 keeps the quotient's estimate within one (else v % c). */
static inline int64_t mod_by_recip(int64_t v, int64_t c, double rc) {
    if (v >= (1LL << 52) || v <= -(1LL << 52) || c >= (1LL << 52)) return v % c;
    int64_t r = v - (int64_t)((double)v * rc) * c;
    if (v >= 0) {
        if (r < 0) r += c;
        else if (r >= c) r -= c;
    } else {
        if (r > 0) r -= c;
        else if (r <= -c) r += c;
    }
    return r;
}

static inline int ascii_lower(int c) {
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

#endif
