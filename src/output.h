/* Result output: one JSON line per statement (--json) or a readable form.
 * Rows are collected in a buffer and printed when the statement ends, so a
 * statement that fails half-way prints only its error.
 *
 * Ownership: Output owns its line buffer (out_free releases it). */
#ifndef MINIDB_OUTPUT_H
#define MINIDB_OUTPUT_H

#include <stdbool.h>
#include <stdio.h>

#include "error.h"
#include "strbuf.h"
#include "value.h"

typedef struct Output {
    bool json;
    FILE *fp;
    StrBuf line;
    int ncols;
    long nrows;
} Output;

void out_init(Output *o, FILE *fp, bool json);
void out_free(Output *o);
void out_begin_rows(Output *o, int ncols, const char *const *names);
void out_row(Output *o, const Value *vals);
void out_end_rows(Output *o);
void out_changes(Output *o, long long changes);
void out_error(Output *o, const DbError *e, int line, int col);
/* Forget a partly built result (before printing an error). */
void out_discard(Output *o);

#endif
