/* Copy-on-write B+tree keyed by rowid on top of the pager
 * (docs/STORAGE.md). Values are opaque byte strings (serialized rows).
 * Changes are applied in batches: every touched node is rewritten to a
 * new page and the old page is freed, so the committed image stays intact
 * until the pager commits. Nodes split by repacking; they are not merged.
 *
 * Page formats (little-endian):
 *   leaf:     u8 1, u8 0, u16 ncells, u32 0, then cells back to back:
 *             i64 rowid, u32 total_len, u16 local_len, local bytes,
 *             [u32 first overflow page if total_len > local_len]
 *   interior: u8 2, u8 0, u16 n, u32 0, then n × (u32 child, i64 max rowid)
 *   overflow: u32 next page (0 = last), then up to 4092 bytes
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
} BtChange;

/* Applies changes (sorted by rowid, each rowid once) to the tree at root
 * (0 = empty) and sets *new_root (0 if the tree became empty). */
bool bt_apply(Pager *p, PageNo root, const BtChange *ch, size_t n, PageNo *new_root);

/* Calls fn for every row in rowid order. With mark, every page of the tree
 * is marked used in the pager (loading). fn returning false stops. */
typedef bool (*BtVisit)(void *ud, int64_t rowid, const uint8_t *data, uint32_t len);
bool bt_scan(Pager *p, PageNo root, bool mark, BtVisit fn, void *ud);
/* Calls fn for the row with this rowid, if the tree has one (a descent
 * through the interior pages; nothing marked). False if corrupt. */
bool bt_get(Pager *p, PageNo root, int64_t rowid, BtVisit fn, void *ud);

/* Frees every page of the tree (the next commit no longer uses them). */
bool bt_free(Pager *p, PageNo root);

#endif
