/* Result output: one JSON line per statement (--json) or a readable form.
 * Rows are collected in a buffer and printed by out_flush when the statement
 * has ended (and was committed), so a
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
    StrBuf *sink;     /* instead of fp: finished lines are appended here */
    StrBuf line;
    int ncols;
    long nrows;
    bool pending;     /* a finished line waits for out_flush */
    bool failed;      /* the last result was an error */
    long long changes; /* the last result's changes (out_changes) */
} Output;

void out_init(Output *o, FILE *fp, bool json);
/* JSON lines appended to sink. */
void out_init_buf(Output *o, StrBuf *sink);
void out_free(Output *o);
void out_begin_rows(Output *o, int ncols, const char *const *names);
void out_row(Output *o, const Value *vals);
void out_end_rows(Output *o);
void out_changes(Output *o, long long changes);
void out_error(Output *o, const DbError *e, int line, int col);
/* {"ok": true} (a request that neither returns rows nor changes any). */
void out_ok(Output *o);
/* Moves src's finished line (pending) to dst, replacing dst's. */
void out_take(Output *dst, Output *src);
/* Prints the finished line (after the statement was committed); an
 * Output without a FILE (scratch) keeps it (out_take). */
void out_flush(Output *o);
/* Forget a partly built result (before printing an error). */
void out_discard(Output *o);

#endif
