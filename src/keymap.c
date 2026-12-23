#include "keymap.h"

#include <stdlib.h>
#include <string.h>

#include "exec_int.h"

void keymap_init(KeyMap *m) {
    memset(m, 0, sizeof *m);
    hm_init(&m->bytes, false);
    sb_init(&m->key);
}

void keymap_free(KeyMap *m) {
    sb_free(&m->key);
    hm_free(&m->bytes);
    free(m->num);
    free(m->at);
}

static size_t place(const KeyMap *m, int64_t v) {
    size_t i = (size_t)(((uint64_t)v * 0x9E3779B97F4A7C15ull) >> 32) & (m->cap - 1);
    while (m->at[i] && m->num[i] != v) i = (i + 1) & (m->cap - 1);
    return i;
}

static void grow(KeyMap *m) {
    KeyMap n = *m;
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

static bool integral(Value v, int64_t *i) {
    if (v.type == VT_INT) {
        *i = v.u.i;
        return true;
    }
    if (v.type != VT_REAL || !(v.u.r >= -9223372036854775808.0 && v.u.r < 9223372036854775808.0)) return false;
    *i = (int64_t)v.u.r;
    return (double)*i == v.u.r;
}

size_t keymap_add(KeyMap *m, const Value *key, int n, bool *fresh) {
    int64_t v;
    *fresh = false;
    if (n == 1 && integral(key[0], &v)) {
        if (m->used * 2 >= m->cap) grow(m);
        const size_t i = place(m, v);
        if (m->at[i]) return m->at[i] - 1;
        m->num[i] = v;
        m->at[i] = (uint32_t)(m->len + 1);
        m->used++;
    } else {
        void *slot = NULL;
        distinct_key(&m->key, key, n);
        if (hm_get(&m->bytes, m->key.buf, m->key.len, &slot)) return (size_t)(uintptr_t)slot - 1;
        hm_put(&m->bytes, m->key.buf, m->key.len, (void *)(uintptr_t)(m->len + 1));
    }
    *fresh = true;
    return m->len++;
}

size_t keymap_find(KeyMap *m, const Value *key, int n) {
    int64_t v;
    if (n == 1 && integral(key[0], &v)) return m->cap ? (size_t)m->at[place(m, v)] - 1 : SIZE_MAX;
    void *slot = NULL;
    distinct_key(&m->key, key, n);
    return hm_get(&m->bytes, m->key.buf, m->key.len, &slot) ? (size_t)(uintptr_t)slot - 1 : SIZE_MAX;
}
