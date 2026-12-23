#include "arena.h"
#include "util.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct ArenaBlock {
    ArenaBlock *next;
    size_t cap;
    size_t used;
    /* data follows, aligned to 16 */
    _Alignas(16) unsigned char data[];
};

void arena_init(Arena *a, size_t block_size) {
    a->head = NULL;
    a->block_size = block_size ? block_size : 64 * 1024;
    a->total = 0;
}

static ArenaBlock *new_block(size_t cap) {
    ArenaBlock *b = xmalloc(sizeof(ArenaBlock) + cap);
    b->next = NULL;
    b->cap = cap;
    b->used = 0;
    return b;
}

/* A block of its own, linked behind the current one so that the current
 * one keeps serving small allocations. */
static void *own_block(Arena *a, ArenaBlock *big) {
    a->total += big->cap;
    big->used = big->cap;
    if (a->head) {
        big->next = a->head->next;
        a->head->next = big;
    } else {
        a->head = big;
    }
    return big->data;
}

void *arena_alloc_raw(Arena *a, size_t n) {
    size_t need = (n + 15) & ~(size_t)15;
    if (need < n) die("arena: allocation too large");
    ArenaBlock *b = a->head;
    if (!b || b->cap - b->used < need) {
        if (need > a->block_size / 4) return own_block(a, new_block(need));
        b = new_block(a->block_size);
        a->total += a->block_size;
        b->next = a->head;
        a->head = b;
    }
    void *p = b->data + b->used;
    b->used += need;
    return p;
}

void *arena_alloc(Arena *a, size_t n) {
    void *p = arena_alloc_raw(a, n);
    memset(p, 0, n);
    return p;
}

char *arena_strndup(Arena *a, const char *s, size_t n) {
    char *p = arena_alloc_raw(a, n + 1);
    if (n) memcpy(p, s, n);
    p[n] = 0;
    return p;
}

void *arena_realloc(Arena *a, void *old, size_t old_n, size_t new_n) {
    if (new_n <= old_n) return old;
    void *p = arena_alloc_raw(a, new_n);
    if (old_n) memcpy(p, old, old_n);
    return p;
}

void arena_reset(Arena *a) {
    ArenaBlock *keep = NULL;
    ArenaBlock *b = a->head;
    while (b) {
        ArenaBlock *next = b->next;
        if (!keep && b->cap == a->block_size) {
            keep = b;
        } else {
            free(b);
        }
        b = next;
    }
    if (keep) {
        keep->used = 0;
        keep->next = NULL;
    }
    a->head = keep;
    a->total = keep ? keep->cap : 0;
}

void arena_free(Arena *a) {
    ArenaBlock *b = a->head;
    while (b) {
        ArenaBlock *next = b->next;
        free(b);
        b = next;
    }
    a->head = NULL;
    a->total = 0;
}

ArenaMark arena_mark(const Arena *a) {
    return (ArenaMark){a->head, a->head ? a->head->next : NULL, a->head ? a->head->used : 0, a->total};
}

void arena_release(Arena *a, ArenaMark m) {
    if (!m.head) {
        arena_free(a);
        return;
    }
    while (a->head != m.head) { /* newer ones come before it … */
        ArenaBlock *b = a->head;
        a->head = b->next;
        free(b);
    }
    while (m.head->next != m.next) { /* … or, blocks of their own, right behind it */
        ArenaBlock *b = m.head->next;
        m.head->next = b->next;
        free(b);
    }
    m.head->used = m.used;
    a->total = m.total;
}

void *arena_save(const Arena *a, size_t *n) {
    size_t total = 0;
    for (const ArenaBlock *b = a->head; b; b = b->next) total += b->used;
    unsigned char *image = xmalloc(total), *p = image;
    for (const ArenaBlock *b = a->head; b; b = b->next) {
        memcpy(p, b->data, b->used);
        p += b->used;
    }
    *n = total;
    return image;
}

void arena_restore(Arena *a, const void *image) {
    const unsigned char *p = image;
    for (ArenaBlock *b = a->head; b; b = b->next) {
        memcpy(b->data, p, b->used);
        p += b->used;
    }
}

void arena_words(const Arena *a, void (*fn)(void *ud, void *word), void *ud) {
    for (ArenaBlock *b = a->head; b; b = b->next) {
        for (size_t i = 0; i + 8 <= b->used; i += 8) fn(ud, b->data + i);
    }
}
