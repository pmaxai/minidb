/* Posting index of an fts5 table (stage 8 step f, text_index method
 * "postings"): term → ascending row positions of the rows whose indexed
 * columns contain the term (any column). Built lazily from Table.rows and
 * rebuilt when Table.version or the row count changes. It only narrows:
 * MATCH and bm25 still test the candidate rows exactly (fts_match.c), so
 * a candidate set is always a superset of the matching rows.
 *
 * Ownership: the FtsIndex belongs to its FtsTable (fts_table_free frees
 * it; clones start without one). Candidate arrays returned by
 * fts_index_candidates live in the given arena. */
#ifndef MINIDB_FTS_INDEX_H
#define MINIDB_FTS_INDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"
#include "catalog.h"

struct FqNode;
struct FqPhrase;
typedef struct FtsIndex FtsIndex;

/* The table's index, built or rebuilt if stale; NULL if the method is
 * switched off (MINIDB_TEXT_INDEX=scan) or t is not an fts5 table. */
FtsIndex *fts_index_get(const Table *t, Arena *a);
void fts_index_free(FtsIndex *ix);
/* Tokens in all indexed columns of all rows (bm25's avgdl). */
int64_t fts_index_tokens(const FtsIndex *ix);

/* Candidate rows of a query tree or of one phrase: *all = true means no
 * narrowing (every row); else pos[0..n) ascending. */
typedef struct FtsCand {
    const uint32_t *pos;
    size_t n;
    bool all;
} FtsCand;

FtsCand fts_index_candidates(const FtsIndex *ix, const struct FqNode *q, Arena *a);
FtsCand fts_index_phrase(const FtsIndex *ix, const struct FqPhrase *ph, Arena *a);

#endif
