/* Memory for rows and caches within a limit (SPEC stage 14).
 *
 * The limit is MINIDB_MEMORY megabytes, else half of the machine's memory
 * (or of what its control group allows). Rows and the large arrays of
 * caches are counted. While they stay within the limit they are ordinary
 * memory; beyond it new ones are pieces of a temporary file without a name
 * (in the database's directory, else in $TMPDIR or /tmp) mapped into
 * memory: the system writes them out and drops them when memory runs
 * short, and reads them back when they are touched. The code using them
 * sees no difference. When the disk has no room for them either, they are
 * ordinary memory again.
 *
 * Ownership: like malloc; release with mem_free (big_free) only. */
#ifndef MINIDB_BIGMEM_H
#define MINIDB_BIGMEM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* The database file beside which temporary files go. */
void mem_set_path(const char *db_path);

/* malloc, realloc and free of arrays that may grow large. */
void *mem_alloc(size_t n);
void *mem_realloc(void *p, size_t n);
void mem_free(void *p);

/* The same for a VEC (util.h). */
void big_vec_grow_(void **items, size_t *cap, size_t elem, size_t need);
#define big_vec_reserve(v, n) big_vec_grow_((void **)(void *)&(v)->items, &(v)->cap, sizeof *(v)->items, (n))
#define big_vec_push(v, x) \
    do { \
        if ((v)->len == (v)->cap) big_vec_reserve((v), (v)->len + 1); \
        (v)->items[(v)->len++] = (x); \
    } while (0)
#define big_vec_free(v) (mem_free((v)->items), memset((v), 0, sizeof *(v)))

/* Would n more bytes exceed the limit? */
bool mem_full(size_t n);
/* Heap memory counted by its owner (n < 0: released). */
void mem_count(ptrdiff_t n);
/* Bytes malloc really gave p. */
size_t mem_heap_size(void *p);

/* n bytes (rounded up to whole pages) aligned to align (a power of two), counted;
 * beyond the limit in the temporary file. big_free wants the same n. */
void *big_alloc(size_t n, size_t align);
void big_free(void *p, size_t n);

#endif
