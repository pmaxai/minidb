/* A flag for each row of a table (rows a statement matched, rows it
 * deletes), all unset. The arrays are kept between statements and rows:
 * whoever takes one unsets the few flags it set and gives it back, so a
 * change of one row costs the same in a table of any size.
 *
 * Ownership: a RowFlags owns its arrays; those not given back (a statement
 * that failed) are freed when the statement ends. */
#ifndef MINIDB_ROWFLAGS_H
#define MINIDB_ROWFLAGS_H

#include <stdbool.h>
#include <stddef.h>

typedef struct RowFlags {
    bool *f[4];
    size_t cap[4];
    bool out[4];
} RowFlags;

/* n flags, all unset. */
bool *flags_take(RowFlags *rf, size_t n);
/* f with the flags of rows[0..n) unset; flags_give takes it back: all are. */
void flags_unset(bool *f, const size_t *rows, size_t n);
void flags_give(RowFlags *rf, const bool *f);
/* f goes back with flags set, nobody knows which; NULL: nothing. */
void flags_drop(RowFlags *rf, const bool *f);
/* The statement is over. */
void flags_end(RowFlags *rf);
void flags_free(RowFlags *rf);

#endif
