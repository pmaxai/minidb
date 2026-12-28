/* The texts of a column as a hash table, for semi-joins and anti-joins over
 * the column copies (colset.h): a text is told by its key (colcache.h
 * TextKey), and where the key is not all of it, by the texts themselves. */
#ifndef MINIDB_TEXTSET_H
#define MINIDB_TEXTSET_H

#include "colcache_int.h"

typedef struct TextEntry {
    uint64_t a, b;
    const char *s; /* the row's own */
    uint32_t h, n;
} TextEntry;

typedef struct TextSet {
    TextEntry *e;
    uint32_t n;     /* different ones */
    int bits;
    uint32_t *slot; /* 1 << bits places: 1 + the number of an entry, 0: none */
} TextSet;

/* Of the values of c, a copy up to date, at the n positions pos (NULL: the
 * first n), those that are texts. NULL: no memory for them. */
TextSet *textset_new(const ColCache *c, const uint32_t *pos, size_t n);
void textset_free(TextSet *x);
/* Which of the rows lo … lo + rows - 1 of c have a text of the set: yes; or
 * may have it, but the copy does not tell (an expression's value): open. */
void textset_block(const TextSet *x, const ColCache *c, size_t lo, size_t rows, uint8_t *yes, uint8_t *open);
/* … of the text at i: 1, 0, -1. */
int textset_at(const TextSet *x, const ColCache *c, size_t i);

#endif
