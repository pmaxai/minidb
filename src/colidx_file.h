/* The data of a column index in the database file (blob.h): the rows by
 * the first column of the index, as an 8-byte prefix of the value that
 * keeps its order (colindex.h colidx_prefix) and the rowid, sorted by
 * both. Lookups return more rows than match when values share a prefix
 * (texts longer than 7 bytes, very large integers); the caller tests the
 * rows.
 *
 * Bytes: u32 COLIDX_FILE_MAGIC, u32 column, i64 rows, the prefixes (u64),
 * the rowids (i64). */
#ifndef MINIDB_COLIDX_FILE_H
#define MINIDB_COLIDX_FILE_H

#include "catalog.h"
#include "pager.h"
#include "strbuf.h"

/* The index of key k of t, if it is in memory and up to date. */
bool colidx_encode(const Table *t, const TableKey *k, StrBuf *sb);

typedef struct ColIdxFile {
    Pager *p;
    PageNo root;
    uint64_t n;
} ColIdxFile;

/* false: damaged, or not of this column. */
bool colidx_file_open(ColIdxFile *f, Pager *p, PageNo root, uint64_t len, int col);
/* How many entries have a prefix below pfx (upto: or equal to it). after:
 * known to be at least so many, and probably few more (0: not known). */
bool colidx_file_rank(const ColIdxFile *f, uint64_t pfx, bool upto, uint64_t after, uint64_t *pos);
/* Entries from … from + n − 1; either array may be NULL. */
bool colidx_file_read(const ColIdxFile *f, uint64_t from, size_t n, uint64_t *pfx, int64_t *rowids);

#endif
