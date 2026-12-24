/* Writing committed states to the file (store.h, docs/STORAGE.md
 * "Commits"): the rows changed in each table, the catalog record of each
 * changed branch and the root record, as one new generation. Used by
 * store.c for a session of its own and by hub.c for the server.
 *
 * Ownership: works on the caller's Branch objects (their tables in
 * Branch.cat, their vector indexes in Branch.vindexes). */
#ifndef MINIDB_STORE_WRITE_H
#define MINIDB_STORE_WRITE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "catrec.h"
#include "exec_int.h"
#include "pager.h"

/* The branches of the generation to write, main first. Those marked in
 * changed (may be NULL: none) have tables, rows or indexes that differ
 * from their catalog record; dropped (may be NULL) was on the list before
 * and gives its pages back. */
typedef struct StoreCommit {
    Pager *pager;
    PagerView *view;     /* the newest generation; becomes the new one */
    Branch **branches;
    size_t n;
    const bool *changed;
    Branch *dropped;
    uint64_t next_uid;
    uint32_t nblobs;     /* index data written (names them) */
    bool *index_later;   /* not NULL: no index data is written, but *index_later set if some should be */
    bool indexes;        /* index data that is old by the pages changed since is written again, too */
    bool (*stop)(void *ud); /* not NULL: index data is given up, and the commit with it, when it says so */
    void *stop_ud;
} StoreCommit;

/* False when the file could not be written; then the branches name the
 * records they named before. Tables need their identities (uid) first.
 * Without any difference nothing is written. */
bool store_write(StoreCommit *c);

/* The bytes of b's catalog record (malloc'd); NULL if damaged. */
uint8_t *store_read_catalog(Pager *p, const PagerView *v, const Branch *b);
/* b->trees as of b's catalog record; false if damaged. */
bool store_branch_trees(Pager *p, const PagerView *v, Branch *b);
void store_set_trees(Branch *b, const DirEntry *e, size_t n, uint64_t gen);

#define STORE_ROOT_FORMAT 3

#endif
