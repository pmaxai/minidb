/* Keyword search in a table whose rows are still in the file, with the
 * index stored there (fts_file.h).
 *
 * The stand-in of the table (cold.h) gets a posting index that knows the
 * words of the file as they are asked for: fts_index.h's functions, and
 * with them MATCH, bm25() and rank, work on it as on one in memory, with
 * the whole table's statistics. Its slots are the file's rows, then those
 * that changed since the index was stored (found by the births of the
 * table's pages and tokenized). A row's words are known only as far as the
 * query's words go; the others are FTS_OTHER.
 *
 * fts_cold_fill puts the rows into the stand-in that can be in the answer:
 * those that match, or the first k by rank.
 *
 * Ownership: the index belongs to the stand-in's CacheSet until
 * fts_cold_end (cold_end, or when the table is read after all); the FtsFile
 * to the Db (fts_file). */
#ifndef MINIDB_FTS_COLD_H
#define MINIDB_FTS_COLD_H

#include "cold_int.h"
#include "fts_index.h"

struct FtsWord;

/* The words of t[0 … len) (a prefix: all that begin so) into ix. */
void fts_cold_need(FtsIndex *ix, const char *word, size_t len, bool prefix);
/* The rows that hold word a (an id) right before b, into ix's pairs. */
void fts_cold_need_pair(FtsIndex *ix, uint32_t a, uint32_t b);
/* fts_index_row_col, fts_index_row_len for ix. */
const uint32_t *fts_cold_row_col(const FtsIndex *ix, size_t r, int c, size_t *n);
size_t fts_cold_row_len(const FtsIndex *ix, size_t r);
size_t fts_cold_nslots(const FtsIndex *ix);
bool fts_cold_live(const FtsIndex *ix, size_t r);
int64_t fts_cold_nrows(const FtsIndex *ix);
/* What fts_index_free does for it. */
void fts_cold_free(FtsIndex *ix);

/* The one source of sc is the stand-in `to` of t, with a MATCH somewhere: if its
 * rows can be found with the stored index, they are put into it. False:
 * they cannot (no index, a term this cannot do, too many rows). *ok =
 * false: the file is damaged. */
bool fts_cold_fill(Scan *sc, Table *t, Table *to, const Expr *where, bool *ok);

/* The same for source k of several in two steps: which slots (there: false, not
 * to be told), and their rows (of: only the rowids it names). */
typedef struct FtsFound {
    FtsIndex *ix;
    const Expr *m, *rank;
    const uint32_t *slots;
    size_t n;
    bool there, exact;
} FtsFound;
bool fts_cold_find(Scan *sc, Table *t, Table *to, const Expr *where, FtsFound *f);
bool fts_cold_rows(Scan *sc, int k, Table *t, Table *to, const FtsFound *f, const Need *of, bool *ok);
void fts_cold_end(Table *to);
/* A table read into memory whose keyword index is stored in the file, and
 * unchanged since: its index in memory is made from that (a pass over the
 * stored words) instead of tokenizing every row. Before fts_index_get. */
void fts_index_offer(Db *db, Table *t);

#endif
