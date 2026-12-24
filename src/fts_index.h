/* Posting index of an fts5 table (stage 8 step f, text_index method
 * "postings"): term → ascending rows whose indexed columns contain the term
 * (any column), plus a forward index: every row's tokens as term ids,
 * column by column, so MATCH and bm25 test a row without tokenizing it
 * again (fts_match.c). Built lazily from Table.rows, then kept up to date
 * with them (fts_build.c; dml_insert.c also calls fts_index_get after
 * INSERT, so the work happens at insert time). Candidate sets only narrow:
 * MATCH still tests each row exactly, so a candidate set is a superset of
 * the matching rows.
 *
 * Rows are numbered by slots, which keep the order of the table's rows
 * but leave gaps where rows were deleted: fts_index_slots and
 * fts_index_positions translate at the borders of the fts modules.
 *
 * Ownership: the FtsIndex belongs to its FtsTable (fts_table_free frees
 * it; clones start without one). It holds a reference (Row.refs) on every
 * row it indexed, so a row it knows can never be freed and its address
 * reused while the index exists. Candidate arrays returned by
 * fts_index_candidates and term id sets live in the given arena. */
#ifndef MINIDB_FTS_INDEX_H
#define MINIDB_FTS_INDEX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "arena.h"
#include "catalog.h"
#include "fts_query.h"

typedef struct FtsIndex FtsIndex;

/* The table's index, built, extended or rebuilt if stale; NULL if the
 * method is switched off (MINIDB_TEXT_INDEX=scan) or t is not an fts5
 * table. */
FtsIndex *fts_index_get(const Table *t, Arena *a);
void fts_index_free(FtsIndex *ix);
/* Is the method on? */
bool fts_index_on(void);
/* Is ix up to date with t? */
bool fts_index_is(const FtsIndex *ix, const Table *t);
/* Whether one was made for a large table of the file since the last call:
 * worth storing there. */
bool fts_index_made(void);
/* It finds the rows of a table that was not read (fts_cold.h): slots are
 * not positions, and most of its rows are not there. */
bool fts_index_is_cold(const FtsIndex *ix);
uint64_t fts_index_serial(const FtsIndex *ix); /* another one whenever its terms or rows changed */
/* Rows of the table. */
int64_t fts_index_nrows(const FtsIndex *ix);
/* Tokens in all indexed columns of all rows (bm25's avgdl). */
int64_t fts_index_tokens(const FtsIndex *ix);

/* Candidate rows of a query tree or of one phrase: *all = true means no
 * narrowing (every row); else slots pos[0..n) ascending. */
typedef struct FtsCand {
    const uint32_t *pos;
    size_t n;
    bool all;
} FtsCand;

FtsCand fts_index_candidates(const FtsIndex *ix, const FqNode *q, Arena *a);
/* Whether q's candidates are exactly its matching rows: single-word
 * terms (prefixes too) under AND / OR / NOT, without column filters,
 * NEAR or ^ (else they are a superset that MATCH must test). */
bool fts_cands_exact(const FqNode *q);
FtsCand fts_index_phrase(const FtsIndex *ix, const FqPhrase *ph, Arena *a);

/* Slots of the rows at positions pos (in a, or pos itself), and the other
 * way round in place. Quick for ascending numbers. */
const uint32_t *fts_index_slots(const FtsIndex *ix, const uint32_t *pos, size_t n, Arena *a);
void fts_index_positions(const FtsIndex *ix, uint32_t *slots, size_t n);
/* All slots are below this; those of deleted rows are not live. */
size_t fts_index_nslots(const FtsIndex *ix);
bool fts_index_live(const FtsIndex *ix, size_t r);

/* Forward index. The slot of the row whose values array is vals (a
 * row of the indexed table, not a copy), or -1. */
long fts_index_row_of(const FtsIndex *ix, const Value *vals);
/* Prefetch of row r's forward data: its column offsets (ids false), or
 * its term ids (ids true: the offsets should be in cache by then). */
void fts_index_prefetch(const FtsIndex *ix, size_t r, bool ids);
/* Column c of row (slot) r as term ids: *n ids. */
const uint32_t *fts_index_row_col(const FtsIndex *ix, size_t r, int c, size_t *n);
/* Postings with counts: the rows (ascending) holding term id and how
 * often each holds it (indexed columns); 0 rows when counts are not
 * kept exactly (fts_index_has_tf false). */
size_t fts_index_term_rows(const FtsIndex *ix, uint32_t id, const uint32_t **pos, const uint16_t **tf);
bool fts_index_has_tf(const FtsIndex *ix);
/* Rows (ascending) where term a stands right before term b in one column
 * (ids; FQ_ID_NONE: no rows), and how often in each: 2-word phrases.
 * False when not known (a count saturated, or FQ_ID_ANY). */
bool fts_index_pair_rows(const FtsIndex *ix, uint32_t a, uint32_t b, const uint32_t **pos, const uint16_t **tf,
                         size_t *n);
/* After an INSERT of `added` rows that no other statement waits for: are the
 * pairs of all rows worth making now? Makes them. */
bool fts_pairs_wanted(const Table *t, size_t added);
void fts_pairs_loaded(const Table *t, size_t added);
size_t fts_index_nterms(const FtsIndex *ix);
/* Tokens of row r in all indexed columns (bm25's |D|). */
size_t fts_index_row_len(const FtsIndex *ix, size_t r);
/* Sets the term's id / id set for this index (fq_term_has), once per
 * index state (FqTerm.serial). */
void fts_index_resolve(const FtsIndex *ix, FqTerm *t, Arena *a);

#endif
