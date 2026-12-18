#include "hashmap.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

static char tombstone_mark;
#define TOMBSTONE (&tombstone_mark)

/* FNV-1a, 64-bit: simple and good enough for names and small keys. */
uint64_t hash_bytes(const void *p, size_t n) {
    const unsigned char *s = p;
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= s[i];
        h *= 1099511628211ULL;
    }
    return h;
}

static uint64_t hash_key(const HashMap *m, const char *k, size_t n) {
    if (!m->nocase) return hash_bytes(k, n);
    uint64_t h = 1469598103934665603ULL;
    for (size_t i = 0; i < n; i++) {
        h ^= (unsigned char)ascii_lower((unsigned char)k[i]);
        h *= 1099511628211ULL;
    }
    return h;
}

static bool key_eq(const HashMap *m, const HmEntry *e, const char *k, size_t n,
                   uint64_t h) {
    if (e->hash != h || e->keylen != n) return false;
    if (n == 0) return true; /* k may be NULL for the empty key */
    if (m->nocase) return ascii_casecmp_n(e->key, n, k, n) == 0;
    return memcmp(e->key, k, n) == 0;
}

void hm_init(HashMap *m, bool nocase) {
    memset(m, 0, sizeof *m);
    m->nocase = nocase;
}

void hm_free(HashMap *m) {
    for (size_t i = 0; i < m->cap; i++) {
        char *k = m->slots[i].key;
        if (k && k != TOMBSTONE) free(k);
    }
    free(m->slots);
    bool nc = m->nocase;
    hm_init(m, nc);
}

static HmEntry *find_slot(const HashMap *m, const char *k, size_t n, uint64_t h) {
    if (!m->cap) return NULL;
    size_t mask = m->cap - 1;
    for (size_t i = h & mask;; i = (i + 1) & mask) {
        HmEntry *e = &m->slots[i];
        if (!e->key) return NULL;
        if (e->key != TOMBSTONE && key_eq(m, e, k, n, h)) return e;
    }
}

static void rehash(HashMap *m, size_t ncap) {
    HmEntry *old = m->slots;
    size_t ocap = m->cap;
    m->slots = xcalloc(ncap, sizeof(HmEntry));
    m->cap = ncap;
    m->used = m->len;
    size_t mask = ncap - 1;
    for (size_t i = 0; i < ocap; i++) {
        HmEntry *e = &old[i];
        if (!e->key || e->key == TOMBSTONE) continue;
        size_t j = e->hash & mask;
        while (m->slots[j].key) j = (j + 1) & mask;
        m->slots[j] = *e;
    }
    free(old);
}

bool hm_get(const HashMap *m, const char *key, size_t n, void **value) {
    HmEntry *e = find_slot(m, key, n, hash_key(m, key, n));
    if (!e) return false;
    if (value) *value = e->value;
    return true;
}

void *hm_put(HashMap *m, const char *key, size_t n, void *value) {
    uint64_t h = hash_key(m, key, n);
    HmEntry *e = find_slot(m, key, n, h);
    if (e) {
        void *old = e->value;
        e->value = value;
        return old;
    }
    if ((m->used + 1) * 4 >= m->cap * 3) {
        size_t nc = m->cap ? m->cap : 8;
        while ((m->len + 1) * 4 >= nc * 3 / 2) nc *= 2;
        rehash(m, nc);
    }
    size_t mask = m->cap - 1;
    size_t i = h & mask;
    while (m->slots[i].key && m->slots[i].key != TOMBSTONE) i = (i + 1) & mask;
    if (!m->slots[i].key) m->used++;
    m->slots[i].key = xstrndup(key, n);
    m->slots[i].keylen = n;
    m->slots[i].hash = h;
    m->slots[i].value = value;
    m->len++;
    return NULL;
}

bool hm_remove(HashMap *m, const char *key, size_t n, void **value) {
    HmEntry *e = find_slot(m, key, n, hash_key(m, key, n));
    if (!e) return false;
    if (value) *value = e->value;
    free(e->key);
    e->key = TOMBSTONE;
    e->value = NULL;
    m->len--;
    return true;
}

bool hm_next(const HashMap *m, size_t *iter, const HmEntry **entry) {
    while (*iter < m->cap) {
        const HmEntry *e = &m->slots[(*iter)++];
        if (e->key && e->key != TOMBSTONE) {
            *entry = e;
            return true;
        }
    }
    return false;
}
