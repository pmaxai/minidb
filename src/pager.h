/* Pager: the database file as 4096-byte pages with copy-on-write commits,
 * shared by several processes (docs/STORAGE.md). Pages 0 and 1 are meta
 * pages; a commit writes its new pages and then the other meta page,
 * which names the commit's generation, the root record, the free pages
 * and (when they fit) the pages written with checksums, so that one sync
 * makes it durable. The pager knows nothing about rows or trees.
 *
 * Every page but the metas starts with a PageHdr whose gen is the
 * generation of the commit that wrote it (its "birth").
 *
 * Readers look at one committed generation through a PagerView: they pin
 * it (pager_pin_newest) so that no commit reuses its pages, and read the
 * pages through a shared mapping (pager_page). One writer at a time, in
 * all processes: pager_lock … pager_begin … pager_commit.
 *
 * Ownership: pager_open returns a Pager the caller frees with pager_close;
 * a PagerView owns its root bytes (pager_view_free). Page pointers point
 * into the mapping and stay valid while the pager is open (their content
 * while the generation is pinned). */
#ifndef MINIDB_PAGER_H
#define MINIDB_PAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PAGE_SIZE 4096
typedef uint32_t PageNo; /* 0 = none (page 0 is a meta page) */

typedef struct Pager Pager;

enum { PG_LEAF = 1, PG_INTERIOR = 2, PG_CHAIN = 3, PG_FREE = 4 };
#define PAGE_HDR 16 /* u8 type, u8 0, u16 count, u32 aux, u64 gen (little-endian) */

static inline uint16_t pg_u16(const uint8_t *p) { return (uint16_t)(p[0] | (p[1] << 8)); }
static inline uint32_t pg_u32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static inline uint64_t pg_u64(const uint8_t *p) { return (uint64_t)pg_u32(p) | (uint64_t)pg_u32(p + 4) << 32; }
static inline void pg_put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v, p[1] = (uint8_t)(v >> 8); }
static inline void pg_put_u32(uint8_t *p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static inline void pg_put_u64(uint8_t *p, uint64_t v) {
    pg_put_u32(p, (uint32_t)v);
    pg_put_u32(p + 4, (uint32_t)(v >> 32));
}
static inline int pg_type(const uint8_t *p) { return p[0]; }
static inline uint32_t pg_count(const uint8_t *p) { return pg_u16(p + 2); }
static inline uint32_t pg_aux(const uint8_t *p) { return pg_u32(p + 4); }
static inline uint64_t pg_gen(const uint8_t *p) { return pg_u64(p + 8); }
/* Zeroes a page buffer and writes its header. */
void pg_init(uint8_t *p, int type, uint32_t count, uint32_t aux, uint64_t gen);

/* A committed generation of the file. */
typedef struct PagerView {
    uint64_t gen;        /* 0 = nothing read yet */
    uint32_t page_count; /* meta pages included */
    uint8_t *root;       /* the root record (owned; NULL when empty) */
    uint32_t root_len;
} PagerView;
void pager_view_free(PagerView *v);

/* Opens or creates the file. NULL with a message in errbuf on failure. */
Pager *pager_open(const char *path, char *errbuf, size_t errlen);
void pager_close(Pager *p);

/* Whether some process has committed something newer than gen (cheap: two
 * loads from the mapping; may be true for a commit just being written). */
bool pager_newer(const Pager *p, uint64_t gen);
/* Reads the newest committed generation into v (kept if it is that one
 * already) and pins it until pager_unpin(p, v->gen). False when the file
 * cannot be read. */
bool pager_pin_newest(Pager *p, PagerView *v);
void pager_unpin(Pager *p, uint64_t gen);
/* Pins gen, which the caller knows to be the newest generation, or checks
 * afterwards with pager_newer. */
bool pager_pin_gen(Pager *p, uint64_t gen);
/* The same without pinning: for the holder of the write lock. */
bool pager_read_newest(Pager *p, PagerView *v);

/* The write lock over all processes. Waits up to timeout_ms; false = busy. */
bool pager_lock(Pager *p, int timeout_ms);
/* Takes it at once or not at all, for work after a statement was answered:
 * others wait for it whatever their timeout is, not as for a writer. */
bool pager_lock_aside(Pager *p);
void pager_unlock(Pager *p);
/* Does another process wait for the write lock? */
bool pager_lock_wanted(Pager *p);

/* Page n of a committed generation the caller has pinned (or of the
 * newest one under the write lock); NULL if n is out of range. */
const uint8_t *pager_page(Pager *p, PageNo n);

/* ---- the running commit (write lock held) ---- */
/* Starts a commit on top of v, the newest generation. */
bool pager_begin(Pager *p, const PagerView *v);
/* The generation the running commit will be. */
uint64_t pager_next_gen(const Pager *p);
/* pager_page, also for pages the running commit wrote. */
const uint8_t *pager_new_page(Pager *p, PageNo n);
PageNo pager_alloc(Pager *p);
/* Page n, written by the commit of generation birth, is no longer used by
 * the running commit's image: reusable at once if the running commit wrote
 * it, else once that commit is durable and no reader needs it. */
void pager_free(Pager *p, PageNo n, uint64_t birth);
/* Writes a page allocated in the running commit. */
bool pager_write(Pager *p, PageNo n, const uint8_t *buf);
/* Makes the running commit durable with this root record; v becomes it.
 * False (and nothing changed for anybody) if it cannot be written. */
bool pager_commit(Pager *p, PagerView *v, const void *root, uint32_t root_len);
/* Forgets the running commit. */
void pager_rollback(Pager *p);

/* A byte string in a chain of pages (first page returned, 0 on failure). */
PageNo pager_write_chain(Pager *p, const uint8_t *data, size_t len);
/* Copies the len bytes of a chain to out; false if it is damaged. */
bool pager_read_chain(Pager *p, PageNo first, uint8_t *out, size_t len);
/* Frees a chain of a committed generation or of the running commit. */
bool pager_free_chain(Pager *p, PageNo first);
#define CHAIN_DATA (PAGE_SIZE - PAGE_HDR)

/* PRAGMA integrity_check, with the write lock: calls fn for every page
 * the newest generation lists as free, and for the pages that hold the
 * free list and the root record (used). False if they are damaged. */
bool pager_each_page(Pager *p, const PagerView *v, void (*fn)(void *ud, PageNo n, bool used), void *ud);

#endif
