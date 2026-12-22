#include "hashmap.h"
#include "util.h"

#include <stdlib.h>
#include <string.h>

static char tombstone_mark;
#define TOMBSTONE (&tombstone_mark)

static uint64_t rotl64(uint64_t x, int r) { return (x << r) | (x >> (64 - r)); }

/* 16 bytes per step in two independent multiply-rotate lanes, then
 * murmur3's finalizer. Byte-at-a-time FNV-1a waited ~4 cycles per byte
 * on its multiply: ~1 µs for a 600-byte text, hashed three times per
 * embed() of a prefetched INSERT. In memory only (never stored). */
uint64_t hash_bytes(const void *p, size_t n) {
    const unsigned char *s = p;
    const uint64_t K1 = 0x9E3779B97F4A7C15ULL, K2 = 0xC2B2AE3D27D4EB4FULL;
    uint64_t h1 = 0x165667B19E3779F9ULL ^ (uint64_t)n, h2 = 0x27D4EB2F165667C5ULL;
    for (; n >= 16; s += 16, n -= 16) {
        uint64_t a, b;
        memcpy(&a, s, 8);
        memcpy(&b, s + 8, 8);
        h1 = rotl64(h1 ^ (a * K1), 31) * K2;
        h2 = rotl64(h2 ^ (b * K2), 29) * K1;
    }
    if (n >= 8) {
        uint64_t a;
        memcpy(&a, s, 8);
        h1 = rotl64(h1 ^ (a * K1), 31) * K2;
        s += 8, n -= 8;
    }
    uint64_t t = 0;
    for (size_t i = 0; i < n; i++) t |= (uint64_t)s[i] << (8 * i);
    h2 = rotl64(h2 ^ (t * K2), 29) * K1;
    uint64_t h = h1 ^ rotl64(h2, 17);
    h ^= h >> 33;
    h *= 0xFF51AFD7ED558CCDULL;
    h ^= h >> 33;
    h *= 0xC4CEB9FE1A85EC53ULL;
    h ^= h >> 33;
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

void hm_copy(HashMap *dst, const HashMap *src, void *(*value)(void *v, void *ud), void *ud) {
    hm_free(dst);
    *dst = *src;
    if (!src->cap) return;
    dst->slots = xmalloc(sizeof(HmEntry) * src->cap);
    memcpy(dst->slots, src->slots, sizeof(HmEntry) * src->cap);
    for (size_t i = 0; i < src->cap; i++) {
        HmEntry *e = &dst->slots[i];
        if (!e->key || e->key == TOMBSTONE) continue;
        e->key = xmalloc(e->keylen + 1);
        if (e->keylen) memcpy(e->key, src->slots[i].key, e->keylen);
        e->key[e->keylen] = 0;
        if (value) e->value = value(e->value, ud);
    }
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

static size_t intset_slot(const IntSet *s, int64_t k) {
    return (size_t)(((uint64_t)k * 0x9E3779B97F4A7C15ull) >> 29) & (s->cap - 1);
}

bool intset_add(IntSet *s, int64_t k) {
    if ((s->n + 1) * 2 > s->cap) {
        size_t ncap = s->cap ? s->cap * 2 : 64;
        IntSet ns = {xmalloc(sizeof(int64_t) * ncap), xcalloc(ncap, 1), ncap, s->n};
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->used[i]) continue;
            size_t j = intset_slot(&ns, s->keys[i]);
            while (ns.used[j]) j = (j + 1) & (ncap - 1);
            ns.keys[j] = s->keys[i];
            ns.used[j] = 1;
        }
        free(s->keys);
        free(s->used);
        *s = ns;
    }
    size_t j = intset_slot(s, k);
    for (; s->used[j]; j = (j + 1) & (s->cap - 1)) {
        if (s->keys[j] == k) return false;
    }
    s->keys[j] = k;
    s->used[j] = 1;
    s->n++;
    return true;
}

void intset_free(IntSet *s) {
    free(s->keys);
    free(s->used);
    *s = (IntSet){0};
}

bool bytesset_add(BytesSet *s, const char *p, uint32_t n) {
    uint64_t h = hash_bytes(p, n);
    if ((s->cnt + 1) * 2 > s->cap) {
        size_t ncap = s->cap ? s->cap * 2 : 64;
        BytesSet ns = {xcalloc(ncap, sizeof(uint64_t)), xcalloc(ncap, sizeof(char *)), xcalloc(ncap, sizeof(uint32_t)),
                       ncap, s->cnt};
        for (size_t i = 0; i < s->cap; i++) {
            if (!s->p[i]) continue;
            size_t j = (size_t)(s->h[i] >> 7) & (ncap - 1);
            while (ns.p[j]) j = (j + 1) & (ncap - 1);
            ns.h[j] = s->h[i], ns.p[j] = s->p[i], ns.n[j] = s->n[i];
        }
        free(s->h);
        free(s->p);
        free(s->n);
        *s = ns;
    }
    static const char empty[1];
    if (!p) p = empty; /* (an empty text may have no bytes: the slot needs a non-NULL mark) */
    size_t j = (size_t)(h >> 7) & (s->cap - 1);
    for (; s->p[j]; j = (j + 1) & (s->cap - 1)) {
        if (s->h[j] == h && s->n[j] == n && (n == 0 || memcmp(s->p[j], p, n) == 0)) return false;
    }
    s->h[j] = h, s->p[j] = p, s->n[j] = n;
    s->cnt++;
    return true;
}

void bytesset_free(BytesSet *s) {
    free(s->h);
    free(s->p);
    free(s->n);
    *s = (BytesSet){0};
}
