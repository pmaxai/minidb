#include "keymap.h"

#include <stdlib.h>
#include <string.h>

#include "exec_int.h"
#include "hashmap.h"

void keymap_init(KeyMap *m) {
    memset(m, 0, sizeof *m);
    sb_init(&m->key);
}

void keymap_free(KeyMap *m) {
    sb_free(&m->key);
    free(m->bytes.slot);
    if (m->bytes.cap) arena_free(&m->bytes.keys);
    for (int i = 0; i < 2; i++) {
        free(m->numbers[i].num);
        free(m->numbers[i].at);
    }
}

static size_t place(const KeyNumbers *m, int64_t v) {
    size_t i = (size_t)(((uint64_t)v * 0x9E3779B97F4A7C15ull) >> 32) & (m->cap - 1);
    while (m->at[i] && m->num[i] != v) i = (i + 1) & (m->cap - 1);
    return i;
}

static void grow(KeyNumbers *m) {
    KeyNumbers n = *m;
    n.cap = m->cap ? m->cap * 2 : 64;
    n.num = xmalloc(sizeof *n.num * n.cap);
    n.at = xcalloc(n.cap, sizeof *n.at);
    for (size_t i = 0; i < m->cap; i++) {
        if (!m->at[i]) continue;
        const size_t j = place(&n, m->num[i]);
        n.num[j] = m->num[i];
        n.at[j] = m->at[i];
    }
    free(m->num);
    free(m->at);
    *m = n;
}

/* The slot of these bytes, or the free one they belong into. */
static ByteKey *slot_of(const KeyBytes *b, uint64_t hash, const char *key, size_t n) {
    size_t i = (size_t)hash & (b->cap - 1);
    for (;; i = (i + 1) & (b->cap - 1)) {
        ByteKey *x = &b->slot[i];
        if (!x->at || (x->hash == hash && x->n == n && memcmp(x->key, key, n) == 0)) return x;
    }
}

static void grow_bytes(KeyBytes *b) {
    if (!b->cap) arena_init(&b->keys, 4096);
    const size_t was = b->cap;
    ByteKey *old = b->slot;
    b->cap = was ? was * 2 : 64;
    b->slot = xcalloc(b->cap, sizeof *b->slot);
    for (size_t i = 0; i < was; i++) {
        if (!old[i].at) continue;
        size_t j = (size_t)old[i].hash & (b->cap - 1);
        while (b->slot[j].at) j = (j + 1) & (b->cap - 1);
        b->slot[j] = old[i];
    }
    free(old);
}

/* Where a number belongs: *i among the whole ones (0), or by a real's bits among the others (1); -1: v is no number. */
static int number(Value v, int64_t *i) {
    if (v.type == VT_INT) {
        *i = v.u.i;
        return 0;
    }
    if (v.type != VT_REAL) return -1;
    if (v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0) {
        *i = (int64_t)v.u.r;
        if ((double)*i == v.u.r) return 0;
    }
    memcpy(i, &v.u.r, sizeof *i);
    return 1;
}

size_t keymap_add(KeyMap *m, const Value *key, int n, bool *fresh) {
    int64_t v;
    *fresh = false;
    const int kind = n == 1 ? number(key[0], &v) : -1;
    if (kind >= 0) {
        KeyNumbers *a = &m->numbers[kind];
        if (a->used * 2 >= a->cap) grow(a);
        const size_t i = place(a, v);
        if (a->at[i]) return a->at[i] - 1;
        a->num[i] = v;
        a->at[i] = (uint32_t)(m->len + 1);
        a->used++;
    } else {
        KeyBytes *b = &m->bytes;
        distinct_key(&m->key, key, n);
        if (b->used * 2 >= b->cap) grow_bytes(b);
        const uint64_t hash = hash_bytes(m->key.buf, m->key.len);
        ByteKey *x = slot_of(b, hash, m->key.buf, m->key.len);
        if (x->at) return x->at - 1;
        char *kept = arena_alloc_raw(&b->keys, m->key.len);
        memcpy(kept, m->key.buf, m->key.len);
        *x = (ByteKey){hash, kept, (uint32_t)m->key.len, (uint32_t)(m->len + 1)};
        b->used++;
    }
    *fresh = true;
    return m->len++;
}

size_t keymap_find(KeyMap *m, const Value *key, int n) {
    int64_t v;
    const int kind = n == 1 ? number(key[0], &v) : -1;
    if (kind >= 0) {
        const KeyNumbers *a = &m->numbers[kind];
        return a->cap ? (size_t)a->at[place(a, v)] - 1 : SIZE_MAX;
    }
    distinct_key(&m->key, key, n);
    return m->bytes.cap ? (size_t)slot_of(&m->bytes, hash_bytes(m->key.buf, m->key.len), m->key.buf, m->key.len)->at - 1 : SIZE_MAX;
}
