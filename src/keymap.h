/* Numbers for lists of values: the first list is 0, the next one that is
 * not equal to it 1, and so on. Equal as GROUP BY and DISTINCT have it
 * (exec_int.h distinct_key): 1 and 1.0 are, NULL and NULL too; texts byte by
 * byte (fold them before for other collations).
 *
 * Ownership: keymap_free frees all of it. */
#ifndef MINIDB_KEYMAP_H
#define MINIDB_KEYMAP_H

#include "arena.h"
#include "strbuf.h"
#include "value.h"

typedef struct KeyNumbers {
    size_t cap, used; /* (open addressing, load <= 1/2) */
    int64_t *num;
    uint32_t *at;     /* number + 1, 0: free */
} KeyNumbers;

typedef struct ByteKey {
    uint64_t hash;
    const char *key;  /* n bytes, in KeyBytes.keys */
    uint32_t n, at;   /* number + 1, 0: free */
} ByteKey;

typedef struct KeyBytes {
    size_t cap, used; /* (the same) */
    ByteKey *slot;
    Arena keys;       /* (once there is a slot) */
} KeyBytes;

typedef struct KeyMap {
    size_t len;       /* how many lists there are */
    KeyNumbers numbers[2]; /* one value that is an integer, or a real that holds one; another real, by its bits */
    KeyBytes bytes;   /* the others, by the bytes of distinct_key */
    StrBuf key;
} KeyMap;

void keymap_init(KeyMap *m);
void keymap_free(KeyMap *m);
/* The number of key[0..n), a new one (*fresh) if it is not there. */
size_t keymap_add(KeyMap *m, const Value *key, int n, bool *fresh);
/* … SIZE_MAX if it is not there. */
size_t keymap_find(KeyMap *m, const Value *key, int n);

#endif
