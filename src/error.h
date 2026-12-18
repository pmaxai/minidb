/* Errors reported to the user. One DbError lives per statement; the first
 * error set wins. `off` is a byte offset in the statement text; the
 * command line turns it into line and column of the whole input.
 *
 * Ownership: plain value type, no heap memory. */
#ifndef MINIDB_ERROR_H
#define MINIDB_ERROR_H

#include <stdbool.h>
#include <stdint.h>

typedef struct DbError {
    bool set;
    const char *code;      /* static string, e.g. "syntax_error" */
    uint32_t off;          /* offset in statement text */
    char message[512];
    char hint[512];
} DbError;

/* Sets the error unless one is already set. Returns false (for chaining). */
bool db_error(DbError *e, const char *code, uint32_t off, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
void db_error_hint(DbError *e, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

#endif
