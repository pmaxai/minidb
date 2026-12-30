/* blocks.h: every block comes once, in order, with what its reader wrote,
 * whatever the number of threads and slots; a pass that ends early; a block
 * that cannot be read. */
#include "blocks.h"

#include <stdio.h>
#include <string.h>

enum { SLOTS = 16, WORDS = 64 };

typedef struct Data {
    uint64_t slot[SLOTS][WORDS];
    uint64_t bad;  /* this block fails (0: none) */
    int work;      /* rounds of work per block */
} Data;

static bool read_block(void *ud, int slot, uint64_t block) {
    Data *d = ud;
    for (int r = 0; r <= d->work; r++) {
        for (int i = 0; i < WORDS; i++) d->slot[slot][i] = block * 1000003 + (uint64_t)i;
    }
    return !d->bad || block != d->bad;
}

static int one(uint64_t from, uint64_t to, int slots, int threads, int work, uint64_t stop, uint64_t bad) {
    static Data d;
    memset(&d, 0, sizeof d);
    d.work = work;
    d.bad = bad;
    Blocks *b = blocks_begin(from, to, slots, threads, read_block, &d);
    int wrong = 0;
    uint64_t block = from;
    for (; block < stop; block++) {
        const int slot = blocks_next(b);
        if (bad && block == bad) {
            wrong += slot != -2;
            break;
        }
        if (block >= to) {
            wrong += slot != -1;
            break;
        }
        if (slot < 0 || slot >= slots) {
            wrong++;
            break;
        }
        for (int i = 0; i < WORDS; i++) wrong += d.slot[slot][i] != block * 1000003 + (uint64_t)i;
    }
    blocks_end(b);
    if (wrong) fprintf(stderr, "blocks %d..%d, %d slots, %d threads, work %d, stop %d, bad %d: wrong at %d\n", (int)from, (int)to, slots, threads, work, (int)stop, (int)bad, (int)block);
    return wrong != 0;
}

int main(void) {
    int bad = 0;
    for (int threads = 0; threads < 5; threads++) {
        for (int slots = 2; slots <= SLOTS; slots += 7) {
            for (int work = 0; work < 200; work += 90) {
                bad += one(0, 700, slots, threads, work, 1000, 0);
                bad += one(5, 6, slots, threads, work, 100, 0);
                bad += one(3, 3, slots, threads, work, 100, 0);
                bad += one(0, 700, slots, threads, work, 40, 0);
                bad += one(0, 700, slots, threads, work, 0, 0);
                bad += one(0, 700, slots, threads, work, 1000, 311);
            }
        }
    }
    return bad != 0;
}
