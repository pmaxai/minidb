/* The catalog records of a database file (docs/STORAGE.md "Catalog"):
 * table definitions as bytes, and the directory of row trees in front.
 *
 * Record: u32 CATREC_FORMAT, u32 tables, per table a directory entry
 * (i64 uid, u32 root page, i64 its generation, i64 rows, i64 last rowid,
 * u32 bytes of its definition), then the definitions in the same order
 * (creation order), then the vector indexes (vindex_encode).
 *
 * Ownership: encoders append to the caller's StrBuf; decoded tables are
 * the caller's (table_free). */
#ifndef MINIDB_CATREC_H
#define MINIDB_CATREC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"
#include "catalog.h"
#include "codec.h"
#include "strbuf.h"

#define CATREC_FORMAT 3

typedef struct DirEntry {
    uint64_t uid;
    uint32_t root;
    uint64_t root_gen, rows;
    int64_t last_rowid;
    uint32_t def_len;
} DirEntry;

/* t's definition (name, columns, keys, indexes, checks, view or fts5
 * text, creation numbers); and its hash, which tells whether a table
 * another process committed is still defined as the one in memory. */
void catrec_enc_def(StrBuf *sb, const Table *t);
uint64_t catrec_hash(const void *def, size_t n);
/* NULL if the bytes are damaged. The table has no rows and no tree yet. */
Table *catrec_dec_def(Dec *d, Arena *a);

/* The directory at the start of a record; NULL (n = 0) if damaged. In a. */
DirEntry *catrec_dec_dir(Dec *d, Arena *a, size_t *n);
void catrec_enc_dir(StrBuf *sb, const DirEntry *e, size_t n);

#endif
