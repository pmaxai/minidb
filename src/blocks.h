/* A pass over a table in blocks, some of them read ahead by other threads:
 * whoever asks gets them one after the other. Where the next one is not there
 * yet, the caller reads one itself instead of waiting, if nobody has begun it. */
#ifndef MINIDB_BLOCKS_H
#define MINIDB_BLOCKS_H

#include <stdbool.h>
#include <stdint.h>

/* Reads a block into a slot (which nobody else uses then), on any thread;
 * false: it cannot be read. */
typedef bool (*BlockRead)(void *ud, int slot, uint64_t block);

typedef struct Blocks Blocks;

/* The blocks [from, to), into slots 0 … slots - 1 (at least 2), with so many
 * threads besides the caller's (fewer if they cannot be started). */
Blocks *blocks_begin(uint64_t from, uint64_t to, int slots, int threads, BlockRead read, void *ud);
/* The slot that has the next block, good until the next call; -1: there are no
 * more, -2: it could not be read. */
int blocks_next(Blocks *b);
/* Waits for the threads; what the slots have is the caller's. */
void blocks_end(Blocks *b);

#endif
