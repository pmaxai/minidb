/* The data of a column index in the database file (blob.h): the rows by
 * the columns of the index, the first two of them as 8-byte prefixes of
 * their values that keep the order (colindex.h colidx_prefix), and the
 * rowids. Lookups return more rows than match when values share a prefix
 * (texts longer than 7 bytes, very large integers); the caller tests the
 * rows.
 *
 * Bytes: u32 COLIDX_FILE_MAGIC, u32 the first column, i64 rows, u32 flags
 * (CF_…), u32 0, the prefixes of the first column (u64), those of the second
 * one (CF_TWO), the rowids (i64). Files written before 2026-12-23 have
 * another magic number and neither flags nor second prefixes. */
#ifndef MINIDB_COLIDX_FILE_H
#define MINIDB_COLIDX_FILE_H

#include "catalog.h"
#include "pager.h"
#include "strbuf.h"

/* The index of key k of t, if it is in memory and up to date. */
bool colidx_encode(const Table *t, const TableKey *k, StrBuf *sb);

enum {
    CF_INTS = 1,  /* ColIndex.ints: the first prefixes hold their numbers in full */
    CF_WHOLE = 2, /* equal first prefixes are equal values (so entries are in the order of both prefixes) */
    CF_TWO = 4    /* there are second prefixes */
};

typedef struct ColIdxFile {
    Pager *p;
    PageNo root;
    uint64_t n;
    uint32_t flags;
    uint64_t head; /* where the prefixes start */
} ColIdxFile;

/* false: damaged, or not of this column. */
bool colidx_file_open(ColIdxFile *f, Pager *p, PageNo root, uint64_t len, int col);
/* How many entries have a prefix below pfx (upto: or equal to it). after:
 * known to be at least so many, and probably few more (0: not known). */
bool colidx_file_rank(const ColIdxFile *f, uint64_t pfx, bool upto, uint64_t after, uint64_t *pos);
/* The same for the second prefix among the entries [from, to), whose first
 * one is the same (CF_TWO and CF_WHOLE). */
bool colidx_file_rank2(const ColIdxFile *f, uint64_t from, uint64_t to, uint64_t pfx, bool upto, uint64_t *pos);
/* Entries from … from + n − 1; either array may be NULL. */
bool colidx_file_read(const ColIdxFile *f, uint64_t from, size_t n, uint64_t *pfx, int64_t *rowids);

#endif
