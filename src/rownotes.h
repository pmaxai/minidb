/* Which rows of a table changed lately, for what is made from its rows and
 * kept (cacheset.h): the rowids of rows replaced or deleted, with the
 * Table.version it happened at, so that a copy made at some version is
 * brought up to date by looking at these rows and not at all.
 *
 * Every change of a row that stays in rowid order is noted (notes_row)
 * and followed by table_touch_noted; appended rows need no notes
 * (table_touch_grown). Any other touch leaves the notes behind, and they
 * begin anew with the next one. A table made from another (table_clone)
 * continues that one's notes, whose versions are smaller than its own.
 *
 * Only the last few hundred changes are kept: comparing all Row pointers
 * is as quick for more. Small tables have no notes.
 *
 * Ownership: owned by the Table; written by the thread that changes it. */
#ifndef MINIDB_ROWNOTES_H
#define MINIDB_ROWNOTES_H

#include "util.h"
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct Table;

#ifndef NOTES_ROWS /* (small_limits.sh makes it small) */
#define NOTES_ROWS ROWS_FROM(2048)
#endif

enum {
    NOTES_MOST = 256,     /* rowids kept */
    NOTES_TABLES = 32,    /* tables one was made from, one after the other, that are remembered */
    NOTES_MIN_ROWS = NOTES_ROWS /* of the table */
};

typedef struct RowNotes {
    uint64_t from;  /* complete for what was made at this version or later, */
    uint64_t at;    /* … as long as the table is at this one */
    size_t len;     /* … and has so many rows */
    int nspan;      /* versions of the tables this one was made from, last its own (no end) */
    int n;
    struct { uint64_t from, to; } span[NOTES_TABLES];
    struct { uint64_t version; int64_t rowid; } row[NOTES_MOST];
} RowNotes;

/* The row with this rowid is about to be replaced or deleted (or just was,
 * before the next touch). */
void notes_row(struct Table *t, int64_t rowid);
/* `was`: the version before a touch that t's notes allow, after which it
 * has `added` more rows (or, noted: any number). */
void notes_follow(struct Table *t, uint64_t was, size_t added, bool noted);
/* c was made from t, with the same rows. */
void notes_clone(struct Table *c, const struct Table *t);
/* Do t's notes cover what changed since version v of t, or of a table it
 * was made from? */
bool notes_know(const struct Table *t, uint64_t v);
/* The rowids (ascending, each once) of all rows replaced or deleted since
 * t, or a table it was made from, was at version v, into out (NOTES_MOST).
 * Rows appended since come after all others. False: not known. */
bool notes_since(const struct Table *t, uint64_t v, int64_t *out, size_t *n);

#endif
