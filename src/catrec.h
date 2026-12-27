/* The catalog records of a database file (docs/STORAGE.md "Catalog"):
 * table definitions as bytes, and the directory of row trees in front.
 *
 * Record: u32 CATREC_FORMAT (or _FILLS), u32 tables, per table a directory entry
 * (i64 uid, u32 root page, i64 its generation, i64 rows, i64 last rowid,
 * u32 bytes of its definition); u32 stored indexes, per index an entry
 * (i64 uid, u32 root page, i64 its generation, i64 pieces, i64 bytes, i64
 * uid of its table, i64 creation number of the index, i64 the generation
 * whose rows it describes, i64 rows changed since); then the definitions
 * in the order of the tables (creation order), then the vector indexes
 * (vindex_encode).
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

#define CATREC_FORMAT 4
/* … of a branch with a Column.fill: programs from before 2026-12-27 would not
 * know what rows that end early have there, and refuse it. */
#define CATREC_FORMAT_FILLS 5

/* The next value of a stored row, column c's; rows made before the column
 * was added end before it. */
static inline Value stored_value(Dec *d, Arena *a, const Column *c) { return d->p < d->end ? dec_value(d, a) : c->fill ? *c->fill : v_null(); }

/* A tree of the branch: a table's rows, or (owner != 0) the data of an
 * index as bytes cut into pieces (blob.h). An index's tree is never
 * changed, only replaced by another one with its own uid; what changed in
 * the table since it was written tells the births of the table's pages
 * (bt_delta since src_gen). */
typedef struct DirEntry {
    uint64_t uid;
    uint32_t root;
    uint64_t root_gen, rows;
    int64_t last_rowid; /* index: its bytes */
    uint32_t def_len;   /* table */
    uint64_t owner;     /* index: uid of its table, */
    uint64_t seq;       /* its creation number, */
    uint64_t src_gen;   /* the generation whose rows it describes, */
    uint64_t changed;   /* rows changed since (counted by the commits) */
} DirEntry;

/* t's definition (name, columns, keys, indexes, checks, view or fts5
 * text, creation numbers); and its hash, which tells whether a table
 * another process committed is still defined as the one in memory. */
void catrec_enc_def(StrBuf *sb, const Table *t);
uint64_t catrec_hash(const void *def, size_t n);
/* NULL if the bytes are damaged. The table has no rows and no tree yet. */
Table *catrec_dec_def(Dec *d, Arena *a);

/* The directory at the start of a record: n tables, then ni indexes; NULL
 * (n = 0) if damaged. In a. */
DirEntry *catrec_dec_dir(Dec *d, Arena *a, size_t *n, size_t *ni);
void catrec_enc_dir(StrBuf *sb, const DirEntry *e, size_t n, size_t ni, bool fills); /* (fills: a definition has a Column.fill) */

#endif
