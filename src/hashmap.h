/* Hash table from byte-string keys to void* values (open addressing,
 * linear probing). Keys can be compared case-sensitively or with ASCII
 * case folding (for SQL names).
 *
 * Ownership: the map copies keys and frees them in hm_free(). Values are
 * not owned: the caller frees what they point to. */
#ifndef MINIDB_HASHMAP_H
#define MINIDB_HASHMAP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct HmEntry {
    char *key;        /* NULL = empty slot; TOMBSTONE marks a removed one */
    size_t keylen;
    uint64_t hash;
    void *value;
} HmEntry;

typedef struct HashMap {
    HmEntry *slots;
    size_t cap;       /* power of two or 0 */
    size_t len;       /* live entries */
    size_t used;      /* live + tombstones */
    bool nocase;
} HashMap;

void hm_init(HashMap *m, bool nocase);
void hm_free(HashMap *m);
/* Returns true and the value if found. */
bool hm_get(const HashMap *m, const char *key, size_t n, void **value);
/* Inserts or replaces. Returns the previous value (or NULL). */
void *hm_put(HashMap *m, const char *key, size_t n, void *value);
/* Removes; returns true if the key was there (old value in *value if given). */
bool hm_remove(HashMap *m, const char *key, size_t n, void **value);

/* dst (emptied first) becomes a copy of src that hm_next walks in the same
 * order: the same slots, keys copied, each value passed through value()
 * (NULL: the same pointers). */
void hm_copy(HashMap *dst, const HashMap *src, void *(*value)(void *v, void *ud), void *ud);

/* Iteration: for (size_t i = 0; hm_next(m, &i, &e);) { ... } */
bool hm_next(const HashMap *m, size_t *iter, const HmEntry **entry);

/* A set of 64-bit integers (open addressing, load ≤ 1/2), for DISTINCT
 * over integers without building byte keys. Zero-initialised = empty;
 * intset_free releases it. */
typedef struct IntSet {
    int64_t *keys;
    uint8_t *used;
    size_t cap, n;
} IntSet;
/* True when k was not in the set (it is now). */
bool intset_add(IntSet *s, int64_t k);
void intset_free(IntSet *s);
/* A set of byte strings that it does not copy (they must outlive it:
 * statement memory or rows), for DISTINCT over texts. Zero-initialised
 * = empty. */
typedef struct BytesSet {
    uint64_t *h;
    const char **p;
    uint32_t *n;
    size_t cap, cnt;
} BytesSet;
/* True when the bytes were not in the set (they are now). */
bool bytesset_add(BytesSet *s, const char *p, uint32_t n);
void bytesset_free(BytesSet *s);

/* An integer, or a real holding an integer (DISTINCT treats 1 and 1.0 as
 * one value), as *k; false for other values. (Value is in value.h: the
 * callers pass its parts.) */
static inline bool intset_key(int is_int, int64_t i, int is_real, double r, int64_t *k) {
    if (is_int) {
        *k = i;
        return true;
    }
    if (is_real && r >= -9223372036854775808.0 && r < 9223372036854775808.0 && (double)(int64_t)r == r) {
        *k = (int64_t)r;
        return true;
    }
    return false;
}

uint64_t hash_bytes(const void *p, size_t n);

#endif
