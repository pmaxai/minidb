/* Small helpers shared by all modules: checked allocation, fatal errors,
 * and a type-generic growable array (Vec).
 *
 * Ownership: xmalloc/xrealloc memory is owned by the caller and released
 * with free(). A Vec owns its items buffer; vec_free() releases it. */
#ifndef MINIDB_UTIL_H
#define MINIDB_UTIL_H

#include <stddef.h>
#include <stdint.h>

_Noreturn void die(const char *msg);
void *xmalloc(size_t n);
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
/* Case-insensitive edit distance (insert, delete, substitute), capped at
 * max + 1 (names longer than 63 bytes count as far apart). */
int name_distance(const char *a, const char *b, int max);
static inline int ascii_lower(int c) {
    return (c >= 'A' && c <= 'Z') ? c + 32 : c;
}

#endif
