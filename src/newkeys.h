/* The unique keys of the rows a statement writes (constraint.c): finds the
 * one an earlier new row has already. For statements with many rows; a few
 * are compared one by one.
 *
 * Ownership: newkeys_free frees it; the rows' values and arrays stay the
 * caller's and must outlive it. */
#ifndef MINIDB_NEWKEYS_H
#define MINIDB_NEWKEYS_H

#include "catalog.h"

typedef struct NewKeys NewKeys;

/* For n rows of t: their values, rowids and which of them are skipped (NULL:
 * none; rows may become skipped later, never the other way). same_key[k]:
 * key k is not asked for (NULL: all are). alone[j]: no other row has row j's
 * PRIMARY KEY (NULL: not known). */
NewKeys *newkeys_new(const Table *t, size_t n, Value *const *vals, const int64_t *rowids, const bool *skip,
                     const bool *same_key, const bool *alone);
void newkeys_free(NewKeys *nk);
/* Row j (added in ascending order) passed its checks. */
void newkeys_add(NewKeys *nk, size_t j);
/* The first row added that is not skipped and has row i's key number k (-1:
 * its rowid); SIZE_MAX: none. */
size_t newkeys_find(NewKeys *nk, int k, size_t i);
/* Row i's key k as key_hash gives it; false: a part of it is NULL. */
bool newkeys_hash(NewKeys *nk, int k, size_t i, uint64_t *h);
/* Row i comes next: what its keys and those of the rows soon after it will be
 * looked for in is on its way from memory. Only if no key of a row changes
 * any more before it is its turn: their hashes are kept. */
void newkeys_ahead(NewKeys *nk, size_t i);

#endif
