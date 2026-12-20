/* Pager: the database file as 4096-byte pages with copy-on-write commits
 * (docs/STORAGE.md). Pages 0 and 1 are meta pages; a commit writes its
 * new pages and the other meta page (listing those pages with checksums,
 * checked at open) and syncs once; a commit too large for the list syncs
 * before the meta as well.
 * The pager knows nothing about rows or trees.
 *
 * Ownership: pager_open returns a Pager the caller frees with
 * pager_close. Page buffers always belong to the caller. */
#ifndef MINIDB_PAGER_H
#define MINIDB_PAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PAGE_SIZE 4096
typedef uint32_t PageNo; /* 0 = none (page 0 is a meta page) */

typedef struct Pager Pager;

/* Opens or creates the file. NULL with a message in errbuf on failure. */
Pager *pager_open(const char *path, char *errbuf, size_t errlen);
void pager_close(Pager *p);

/* Root page of the current image (0 = empty database). */
PageNo pager_root(const Pager *p);
uint64_t pager_generation(const Pager *p);
/* Pages in the current image, meta pages included. */
uint32_t pager_page_count(const Pager *p);

/* Reads page n (committed or written in the running commit). */
bool pager_read(Pager *p, PageNo n, uint8_t *buf);

/* While loading: page n belongs to the current image. pager_load_done
 * then frees every page that was not marked. */
void pager_mark_used(Pager *p, PageNo n);
void pager_load_done(Pager *p);
/* Sweep (between commits): forget which pages are used; mark every page
 * still reachable with pager_mark_used, then pager_load_done frees the
 * rest. */
void pager_sweep_begin(Pager *p);
void pager_sweep_abort(Pager *p); /* keeps the free pages as they were */
/* While keep is set (several branches share pages), pager_free ignores
 * pages of the committed image (except as pager_set_owner allows): they
 * leak until the next sweep. Pages allocated by the running commit are
 * still freed. */
void pager_keep_pages(Pager *p, bool keep);
/* Pages allocated from now on belong to owner (a branch id, not 0). While
 * pages are kept, pager_free still frees a page that owner allocated
 * after sequence number since (the branch's last fork): no other branch
 * can refer to it. */
void pager_set_owner(Pager *p, uint32_t owner, uint64_t since);
uint64_t pager_seq(const Pager *p); /* allocations so far in this session */

/* A page number for a new page of the running commit. */
PageNo pager_alloc(Pager *p);
/* Page n is no longer used by the running commit's image (reusable once
 * that commit is durable). */
void pager_free(Pager *p, PageNo n);
/* Writes a page allocated in the running commit. */
bool pager_write(Pager *p, PageNo n, const uint8_t *buf);
/* Makes the running commit durable with the given root. */
bool pager_commit(Pager *p, PageNo root);
/* Forgets the running commit: its pages become free again. */
void pager_rollback(Pager *p);

#endif
