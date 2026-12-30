/* Arena: bump allocator made of linked blocks, freed all at once.
 *
 * Ownership: everything allocated from an arena belongs to it and is freed
 * by arena_free() (or reset by arena_reset()). Never free() arena memory.
 * The executor gives each statement its own arena, so values, syntax trees
 * and temporary strings of one statement die together. */
#ifndef MINIDB_ARENA_H
#define MINIDB_ARENA_H

#include <stdbool.h>
#include <stddef.h>

typedef struct ArenaBlock ArenaBlock;

typedef struct Arena {
    ArenaBlock *head;     /* current block, newest first */
    size_t block_size;    /* size of new regular blocks */
    size_t total;         /* bytes of all its blocks (statement memory checks) */
    bool clean;           /* new blocks are zeros: what lies between two allocations, too (for arena_words) */
} Arena;

void arena_init(Arena *a, size_t block_size);
/* Returns zeroed memory aligned to 16 bytes. Aborts on out-of-memory. */
void *arena_alloc(Arena *a, size_t n);
/* Like arena_alloc but not zeroed. */
void *arena_alloc_raw(Arena *a, size_t n);
char *arena_strndup(Arena *a, const char *s, size_t n);
/* Grow an arena allocation; old content copied, old memory stays in arena. */
void *arena_realloc(Arena *a, void *old, size_t old_n, size_t new_n);
/* Free all blocks but keep the first one for reuse. */
void arena_reset(Arena *a);
void arena_free(Arena *a);
/* What is allocated from now on goes at arena_release (marks nest). */
typedef struct ArenaMark {
    ArenaBlock *head, *next;
    size_t used, total;
} ArenaMark;
ArenaMark arena_mark(const Arena *a);
void arena_release(Arena *a, ArenaMark m);
/* Does p point into what was allocated since m? */
bool arena_holds(const Arena *a, ArenaMark m, const void *p);
/* What everything allocated so far holds, as one malloc'd buffer of *n
 * bytes; arena_restore puts it back (nothing may have been allocated or
 * freed in between): pointers into the arena stay valid. */
void *arena_save(const Arena *a, size_t *n);
void arena_restore(Arena *a, const void *image);
/* Calls fn for each allocated 8-byte word (of a clean arena: what no one
 * wrote is 0, not what the memory held before). */
void arena_words(const Arena *a, void (*fn)(void *ud, void *word), void *ud);

#endif
