#include "textset.h"

#include <stdlib.h>
#include <string.h>

enum { AHEAD = 12 };

static inline uint64_t key_hash(uint64_t a, uint64_t b, uint32_t h) {
    uint64_t x = (a ^ h) * 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 32) ^ b) * 0xC2B2AE3D27D4EB4Full;
    return x ^ (x >> 29);
}

/* The keys at i; a column without second halves (none of its texts needs one). */
static inline uint64_t half(const ColCache *c, size_t i) { return c->i2 ? (uint64_t)c->i2[i] : 0; }
static inline uint32_t tail(const ColCache *c, size_t i) { return c->i2 ? c->th[i] : 0; }

/* The text itself (NULL: only its key is here). */
static inline const Value *text_of(const ColCache *c, size_t i) {
    const Row *r = c->of ? NULL : c->rows[i];
    return r && r->vals[c->col].type == VT_TEXT ? &r->vals[c->col] : NULL;
}

static uint32_t *place(const TextSet *x, uint64_t hash) { return &x->slot[hash >> (64 - x->bits)]; }

static void add(TextSet *x, const ColCache *c, size_t i) {
    const uint64_t a = (uint64_t)c->iv[i], b = half(c, i);
    const uint32_t h = tail(c, i);
    const Value *v = text_of(c, i);
    size_t at = key_hash(a, b, h) >> (64 - x->bits);
    for (; x->slot[at]; at = (at + 1) & (((size_t)1 << x->bits) - 1)) {
        const TextEntry *e = &x->e[x->slot[at] - 1];
        if (e->a == a && e->b == b && e->h == h && (!h || (e->n == v->n && memcmp(e->s, v->u.s, e->n) == 0))) return;
    }
    x->e[x->n] = (TextEntry){a, b, v->u.s, h, v->n};
    x->slot[at] = ++x->n;
}

TextSet *textset_new(const ColCache *c, const uint32_t *pos, size_t n) {
    if (n > 1u << 26 || c->of || !c->i2) return NULL;
    TextSet *x = calloc(1, sizeof *x);
    if (!x) return NULL;
    x->bits = 4;
    while (((size_t)1 << x->bits) < n * 2) x->bits++;
    x->slot = calloc((size_t)1 << x->bits, sizeof *x->slot);
    x->e = malloc(sizeof *x->e * (n + 1));
    if (!x->slot || !x->e) {
        textset_free(x);
        return NULL;
    }
    for (size_t j = 0; j < n; j++) {
        if (j + AHEAD < n) {
            const size_t k = pos ? pos[j + AHEAD] : j + AHEAD;
            __builtin_prefetch(place(x, key_hash((uint64_t)c->iv[k], half(c, k), tail(c, k))));
            __builtin_prefetch(c->rows[k]);
        }
        const size_t i = pos ? pos[j] : j;
        if (c->kind[i] == 4) add(x, c, i);
    }
    TextEntry *less = realloc(x->e, sizeof *x->e * (x->n + 1));
    if (less) x->e = less;
    return x;
}

void textset_free(TextSet *x) {
    if (!x) return;
    free(x->slot);
    free(x->e);
    free(x);
}

int textset_at(const TextSet *x, const ColCache *c, size_t i) {
    const uint64_t a = (uint64_t)c->iv[i], b = half(c, i);
    const uint32_t h = tail(c, i);
    for (size_t at = key_hash(a, b, h) >> (64 - x->bits); x->slot[at]; at = (at + 1) & (((size_t)1 << x->bits) - 1)) {
        const TextEntry *e = &x->e[x->slot[at] - 1];
        if (e->a != a || e->b != b || e->h != h) continue;
        if (!h) return 1;
        const Value *v = text_of(c, i);
        if (!v) return -1;
        if (e->n == v->n && memcmp(e->s, v->u.s, e->n) == 0) return 1;
    }
    return 0;
}

void textset_block(const TextSet *x, const ColCache *c, size_t lo, size_t rows, uint8_t *yes, uint8_t *open) {
    for (size_t j = 0; j < rows; j++) {
        if (j + AHEAD < rows) __builtin_prefetch(place(x, key_hash((uint64_t)c->iv[lo + j + AHEAD], half(c, lo + j + AHEAD), tail(c, lo + j + AHEAD))));
        const int in = c->kind[lo + j] == 4 ? textset_at(x, c, lo + j) : 0;
        yes[j] = in == 1;
        open[j] = in < 0;
    }
}
