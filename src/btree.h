/* Copy-on-write B+tree keyed by rowid on top of the pager
 * (docs/STORAGE.md). Values are opaque byte strings (serialized rows).
 * Changes are applied in batches: every touched node is rewritten to a
 * new page and the old page is freed, so committed trees stay intact.
 *
 * Page bodies (after the pager's page header, little-endian):
 *   leaf (count = cells): cells back to back: i64 rowid, u32 total_len,
 *             u16 local_len, local bytes, [u32 first page of a chain with
 *             the whole value, if total_len > local_len]
 *   interior (count = entries): n × (u32 child, u32 rows below it, i64
 *             largest rowid, u64 generation that wrote the child)
 * An entry's generation tells what changed since an earlier state of the
 * same tree without reading the child (bt_delta).
 *
 * Several branches may share pages; the caller tells which (BtShare), and
 * shared pages are not freed.
 *
 * Ownership: the caller owns change data and the pager. */
#ifndef MINIDB_BTREE_H
#define MINIDB_BTREE_H

#include "pager.h"

typedef struct BtChange {
    int64_t rowid;
    bool del;            /* delete; otherwise insert or replace */
    const uint8_t *data;
    uint32_t len;
    bool cell;           /* data is the finished leaf cell, len bytes of it (bt_cell_header and
                            the value behind it): taken as it is, not copied before the page */
} BtChange;

/* A leaf cell of a value that fits a leaf (at most BT_LOCAL_MAX bytes):
 * BT_CELL_HDR bytes written by bt_cell_header, then the value. */
enum { BT_CELL_HDR = 14 };
#define BT_LOCAL_MAX (PAGE_SIZE - PAGE_HDR - BT_CELL_HDR) /* larger values go to a chain */
void bt_cell_header(uint8_t *cell, int64_t rowid, uint32_t len);

/* A tree: its root page (0 = empty), the generation that wrote that page
 * and the number of rows. */
typedef struct BtTree {
    PageNo root;
    uint64_t gen;
    uint64_t rows;
} BtTree;

/* Whether a page freed from this tree is still part of another one:
 * page (a node whose subtree covers rowid key, or with chain set the first
 * page of rowid key's chain), written by generation gen. NULL: never. */
typedef struct BtShare {
    bool (*shared)(void *ud, PageNo page, bool chain, int64_t key, uint64_t gen);
    void *ud;
} BtShare;

/* Applies changes (sorted by rowid, each rowid once) to the tree and sets
 * *out. For the running commit only. */
bool bt_apply(Pager *p, const BtTree *t, const BtChange *ch, size_t n, const BtShare *sh, BtTree *out);
/* Frees every page of the tree. For the running commit only. */
bool bt_free(Pager *p, PageNo root, const BtShare *sh);

/* Calls fn for every row in rowid order; fn returning false stops (and
 * bt_scan returns false). */
typedef bool (*BtVisit)(void *ud, int64_t rowid, const uint8_t *data, uint32_t len);
bool bt_scan(Pager *p, PageNo root, BtVisit fn, void *ud);
/* Calls fn for the row with this rowid, if the tree has one. False if the
 * tree is damaged. */
bool bt_get(Pager *p, PageNo root, int64_t rowid, BtVisit fn, void *ud);
/* The same for n rowids in ascending order, each once: quicker where they
 * are close to each other. */
bool bt_get_each(Pager *p, PageNo root, const int64_t *ids, size_t n, BtVisit fn, void *ud);
/* bt_get, if the row's page was written by generation since or before:
 * the row is then as it was in that generation. */
bool bt_get_old(Pager *p, PageNo root, int64_t rowid, uint64_t since, BtVisit fn, void *ud);

/* How many rows have a rowid below rowid (upto: or equal to it). */
bool bt_rank(Pager *p, PageNo root, int64_t rowid, bool upto, uint64_t *n);
/* Calls fn for n rows from the from-th on (0 = the first), in rowid order;
 * stops as bt_scan. False also if there are not so many (a damaged count). */
bool bt_slice(Pager *p, PageNo root, uint64_t from, uint64_t n, BtVisit fn, void *ud);

/* A value of len bytes lies in one piece in a page: what fn gets is then
 * in the mapping of the file, else in a buffer for the call only. */
bool bt_in_page(uint32_t len);
/* The mean size of a row's bytes, judged by the first leaf. */
bool bt_row_bytes(Pager *p, PageNo root, uint64_t *bytes);
/* What finding one row costs, in rows read one after the other while the
 * whole tree is read: about 2 µs against 0.1 µs and 0.7 ns a byte. */
static inline uint64_t bt_descent(Pager *p, PageNo root) {
    uint64_t bytes = 0;
    bt_row_bytes(p, root, &bytes);
    return 1 + 2000 / (100 + bytes * 7 / 10);
}
/* As many of a tree's rows are worth looking up one by one. */
static inline uint64_t bt_worth(Pager *p, PageNo root, uint64_t rows) { return rows / 3 / bt_descent(p, root) + 100; }

/* What changed since generation `since`, when the tree was the same
 * tree's earlier state: in rowid order, keep(rows, max) for a run of rows
 * that are as they were (the last one's rowid is max), row for every row
 * of a rewritten leaf. since 0: every row. */
typedef struct BtDelta {
    BtVisit row;
    bool (*keep)(void *ud, uint64_t rows, int64_t max);
    void *ud;
    /* another way to tell what stayed (instead of since; may be NULL):
     * whether the subtree at page, whose largest rowid is max, is known */
    bool (*same)(void *ud, PageNo page, int64_t max);
    void *same_ud;
} BtDelta;
bool bt_delta(Pager *p, const BtTree *t, uint64_t since, const BtDelta *cb);

/* Checks the whole tree (order, counts, generations up to max_gen, every
 * value readable), calling page for each of its pages (chains included);
 * page returning false says that this page and all below it were checked
 * before (another branch's tree has them). NULL if it is sound, else what
 * is wrong. */
const char *bt_check(Pager *p, const BtTree *t, uint64_t max_gen, bool (*page)(void *ud, PageNo n), void *ud);

/* Whether tree root holds this page where rowid key lives (see BtShare).
 * running: the tree may have pages of the running commit. */
bool bt_holds(Pager *p, PageNo root, PageNo page, bool chain, int64_t key, bool running);

#endif
