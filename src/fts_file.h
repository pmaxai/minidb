/* The data of a keyword index in the database file (blob.h), made from the
 * posting index in memory (fts_index_int.h) and read by searches in
 * processes that did not read the table (fts_cold.c).
 *
 * Bytes, little-endian, for n rows (numbered 0 … n − 1 in rowid order), c
 * columns and m different words:
 *   lengths: per column n numbers of 2 (or 4) bytes, a row's words there
 *   rowids: n × i64
 *   per word, in the order of their bytes: its rows, then its places. Rows:
 *     varints, per row (gap to the one before) · 2 + (1 if it occurs more
 *     than once), then how often if so. Places: varints, per occurrence the
 *     gap to the one before in the row, or the number of words before it in
 *     the row (all columns together)
 *   the words' bytes, one behind the other
 *   m + 1 records of 24 bytes: u64 where the word's rows start, u32 rows,
 *     u32 bytes of rows, u32 bytes of places, u32 where its bytes start in
 *     the words (the last one: only that)
 *   64 bytes: u32 FTS_FILE_MAGIC, c, n, m, bytes per length, 0; u64 words
 *     in all rows, where the rowids, the words' bytes, the records start; 0
 *
 * Ownership: an FtsFile is freed by fts_file_free; what the readers give
 * is malloc'd and the caller's. */
#ifndef MINIDB_FTS_FILE_H
#define MINIDB_FTS_FILE_H

#include "blob.h"

struct FtsIndex;

/* DirEntry.seq of a table's keyword index (indexes have small numbers). */
#define FTS_FILE_SEQ ((uint64_t)INT64_MAX)

/* False if the index cannot be written this way. */
bool fts_encode(const struct FtsIndex *ix, BlobOut *o);

typedef struct FtsFile {
    Pager *p;
    PageNo root;
    uint32_t ncols, nrows, nterms, width;
    uint64_t ntok, at_rowids, at_words, at_terms;
    uint32_t *len;  /* per row: its words in all columns */
    void *lens;     /* the lengths as they are (ncols > 1), else NULL */
    const uint8_t *all; /* the words' data and all after it, from all_from on, in memory (fts_file_all); NULL: read piece by piece */
    uint64_t all_from;
} FtsFile;

/* All of the words' data at once (malloc'd, NULL if it cannot be read): a
 * copy of f with this as `all` serves several threads. */
uint8_t *fts_file_all(const FtsFile *f, uint64_t *from);

/* NULL if the data is damaged. */
FtsFile *fts_file_open(Pager *p, PageNo root, uint64_t len);
void fts_file_free(FtsFile *f);

/* A row's words in column c. */
uint32_t fts_file_len(const FtsFile *f, uint32_t row, uint32_t c);
bool fts_file_rowid(const FtsFile *f, uint32_t row, int64_t *rowid);
bool fts_file_rowids(const FtsFile *f, int64_t *all);
/* How many rows have a rowid below this one. */
bool fts_file_rank(const FtsFile *f, int64_t rowid, uint32_t *rank);

/* The number of the first word that is not below key[0 … len) in the order
 * of bytes. */
bool fts_file_find(const FtsFile *f, const char *key, size_t len, uint32_t *no);
/* Word no: its bytes (malloc'd, a 0 behind them) and its record. */
typedef struct FtsWord {
    char *key;
    uint32_t len;
    uint64_t at;
    uint32_t rows, row_bytes, place_bytes;
} FtsWord;
bool fts_file_word(const FtsFile *f, uint32_t no, FtsWord *w);
/* Its rows and how often it is in each (room for w->rows each). */
bool fts_file_rows(const FtsFile *f, const FtsWord *w, uint32_t *rows, uint16_t *often);
/* Its places: those of row i are places[first[i] … first[i + 1]); often as
 * fts_file_rows gave it, first with room for w->rows + 1; *places
 * malloc'd. */
bool fts_file_places(const FtsFile *f, const FtsWord *w, const uint16_t *often, uint32_t *first, uint32_t **places);

#endif
