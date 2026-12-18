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

/* Iteration: for (size_t i = 0; hm_next(m, &i, &e);) { ... } */
bool hm_next(const HashMap *m, size_t *iter, const HmEntry **entry);

uint64_t hash_bytes(const void *p, size_t n);

#endif
