/* Bytes in a tree of their own: the data of an index (DirEntry in
 * catrec.h), cut into pieces that each fill a leaf page. Written once,
 * read in parts from the mapped file.
 *
 * Ownership: buffers are the caller's. */
#ifndef MINIDB_BLOB_H
#define MINIDB_BLOB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "btree.h"

/* For the running commit only. */
bool blob_write(Pager *p, const void *data, size_t len, BtTree *out);
/* len bytes from off on into out; false when the tree is damaged or has
 * fewer. */
bool blob_read(Pager *p, PageNo root, uint64_t off, size_t len, void *out);

#endif
