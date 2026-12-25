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

/* Written from front to end, in the running commit only: blob_end frees o
 * and gives the tree and the length; false if the file could not be
 * written. */
typedef struct BlobOut BlobOut;
BlobOut *blob_begin(Pager *p);
void blob_put(BlobOut *o, const void *data, size_t len);
/* From now on stop(ud) is asked now and then whether to give up; then
 * blob_ok is false (as after an error), and blob_end will be. */
void blob_ask(BlobOut *o, bool (*stop)(void *ud), void *ud);
bool blob_ok(const BlobOut *o);
bool blob_end(BlobOut *o, BtTree *out, uint64_t *len);
/* len bytes from off on into out; false when the tree is damaged or has
 * fewer. */
bool blob_read(Pager *p, PageNo root, uint64_t off, size_t len, void *out);
/* The piece that begins at byte no * BLOB_PIECE where it lies in the mapped
 * file (not aligned), *len bytes; NULL: there is none. */
enum { BLOB_PIECE = 4064 };
const uint8_t *blob_piece(Pager *p, PageNo root, uint64_t no, uint32_t *len);

#endif
