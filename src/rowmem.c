#include "rowmem.h"

#include "bigmem.h"

#include <pthread.h>

enum { CHUNK = 2 * 1024 * 1024, HEAP_FIRST = 512 * 1024 };

/* At the start of a chunk; a row's chunk is found by its address. */
typedef struct RowChunk {
    size_t live;  /* rows still referenced; HELD more while it is filled */
    size_t n;     /* bytes; more than CHUNK for a single larger row */
} RowChunk;

enum { HEAD = 64 };
static const size_t HELD = (size_t)1 << 40;

static void chunk_drop(RowChunk *c, size_t rows) {
    size_t left = rows_threaded ? __atomic_sub_fetch(&c->live, rows, __ATOMIC_ACQ_REL) : (c->live -= rows);
    if (!left) big_free(c, c->n);
}

void row_free(Row *r) {
    if (r->chunked) {
        chunk_drop((RowChunk *)((uintptr_t)r & ~(uintptr_t)(CHUNK - 1)), 1);
    } else {
        mem_count(-(ptrdiff_t)mem_heap_size(r));
        free(r);
    }
}

static Row *heap_row(size_t n) {
    Row *r = xmalloc(n);
    r->chunked = 0;
    mem_count((ptrdiff_t)mem_heap_size(r));
    return r;
}

static Row *chunk_row(RowBulk *b, size_t n) {
    n = (n + 15) & ~(size_t)15;
    if (!b->cur || b->at + n > b->cur->n) {
        size_t taken = b->taken, heap = b->heap;
        if (b->cur) chunk_drop(b->cur, HELD - taken);
        size_t size = HEAD + n <= CHUNK ? CHUNK : (HEAD + n + CHUNK - 1) & ~(size_t)(CHUNK - 1);
        *b = (RowBulk){big_alloc(size, CHUNK), HEAD, 0, heap};
        b->cur->live = HELD;
        b->cur->n = size;
    }
    Row *r = (Row *)(void *)((char *)b->cur + b->at);
    r->chunked = 1;
    b->at += n;
    b->taken++;
    return r;
}

void row_bulk_end(RowBulk *b) {
    if (b->cur) chunk_drop(b->cur, HELD - b->taken);
    *b = (RowBulk){0};
}

Row *row_bulk_space(RowBulk *b, size_t n) {
#ifdef __SANITIZE_ADDRESS__ /* (which watches the bounds of malloc'd blocks only) */
    if (!mem_full(n)) return heap_row(n);
#endif
    if (!b->cur && b->heap < HEAP_FIRST && !mem_full(n)) {
        b->heap += n;
        return heap_row(n);
    }
    return chunk_row(b, n);
}

/* Single rows beyond the limit, from any thread. */
static RowBulk over;
static pthread_mutex_t over_mu = PTHREAD_MUTEX_INITIALIZER;

Row *row_space(size_t n) {
    if (!mem_full(n)) return heap_row(n);
    pthread_mutex_lock(&over_mu);
    Row *r = chunk_row(&over, n);
    pthread_mutex_unlock(&over_mu);
    return r;
}
