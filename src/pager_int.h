/* Private to the pager (pager.h): pager.c maps the file, reads the meta
 * pages, opens and locks; pager_write.c keeps the free pages, the pages of
 * the running commit, chains and the commit itself. */
#ifndef MINIDB_PAGER_INT_H
#define MINIDB_PAGER_INT_H

#include "pager.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>

#include "util.h"

#define FORMAT_VERSION 2
/* Meta page (little-endian):
 *   0 magic, 8 u32 version, 12 u32 page size, 16 u64 generation,
 *   24 u32 page count, 28 u32 root chain (0 = the root record is inline),
 *   32 u32 root length, 36 u32 free chunk chain, 40 u16 free groups,
 *   42 u16 pages written, then the inline root record, the free groups
 *   (u64 generation that freed them, u32 n, n × u32 page) and the pages
 *   this commit wrote (u32 page, u32 checksum); the last 8 bytes are the
 *   checksum of the rest.
 * A commit that lists its pages needs one sync: data and meta reach the
 * disk in any order, and at open a meta whose pages do not match is a
 * commit that never finished. No list (0 pages): nothing to check. */
#define META_BODY 44
#define META_SUM (PAGE_SIZE - 8)
#define ROOT_INLINE_MAX 1200
#define FREE_BYTES_MAX 1800
/* Free pages past the inline ones: chunk pages (PG_FREE: count, aux = the
 * next chunk, then u64 generation, count × u32), newest on top. Small
 * enough that what is left of a chunk taken up fits inline again. */
#define CHUNK_MAX 250

#define SEG_BITS 30 /* the file is mapped in pieces of 1 GB */
#define SEG_PAGES ((uint32_t)1 << (SEG_BITS - 12))
#define SEGS (1u << (32 - (SEG_BITS - 12)))

enum { PEND_MAX = 1024, PEND_SLOTS = 4096 };

typedef struct FreeEnt {
    PageNo no;
    uint64_t gen; /* the commit that freed it */
} FreeEnt;

typedef struct Pin {
    uint64_t gen;
    int n;
    bool told; /* other processes see it (a reader lock) */
} Pin;

struct Pager {
    int fd;
    uint8_t *seg[SEGS]; /* mapped pieces (NULL = not yet) */
    pthread_mutex_t mu; /* seg, pins */
    VEC(Pin) pins;      /* generations this process reads */
    bool writer;        /* holds the write lock: nobody else needs to know them */
    bool aside;         /* … taken with pager_lock_aside */
    uint64_t synced;    /* newest generation known to be on disk: made by this process */
    uint32_t limit;     /* pages of the newest generation seen: the file is at least this long */
    /* the running commit */
    bool running;
    uint64_t next_gen;
    uint32_t base_count, next_count;
    uint64_t safe;          /* pages freed by commits up to this one are reusable */
    VEC(FreeEnt) waiting;   /* free, but a reader may still need them */
    VEC(PageNo) ready;      /* reusable now, in descending order at the start */
    PageNo chunks;          /* free chunk chain */
    bool chunk_blocked;     /* its first chunk is still needed by a reader */
    VEC(PageNo) freed;      /* freed by the running commit */
    /* its written pages, kept until the commit (or until PEND_MAX are
     * waiting) and then written in page order, each run of consecutive
     * pages with one pwritev */
    uint8_t *pend;
    PageNo *pend_no;        /* page in each buffer; 0 = freed again */
    size_t npend;
    uint32_t *pend_slot;    /* open addressing: buffer + 1 by page */
    bool flushed;           /* pages went to the file before the commit: not listed */
    PageNo root_chain;      /* of the generation it builds on */
    uint64_t meta_gen;      /* generation in meta: the last commit's, while it is the newest */
    uint8_t meta[PAGE_SIZE];
};

/* pager.c's, for pager_write.c */
bool pager_newest_meta(Pager *p, uint8_t *m);
const uint8_t *pager_mapped(Pager *p, PageNo n);
bool pager_full_pwrite(int fd, const uint8_t *buf, size_t n, off_t off);
void pager_meta_head(uint8_t *m, uint64_t gen, uint32_t count);
uint32_t pager_page_sum(const uint8_t *b);
void pager_meta_finish(uint8_t *m);
void pager_raise_limit(Pager *p, uint32_t count);
uint64_t pager_block_sum(const uint8_t *b, size_t n);
static inline off_t page_off(PageNo n) { return (off_t)n * PAGE_SIZE; }
static inline int slot_of(uint64_t gen) { return (int)(gen & 1); }

#endif
