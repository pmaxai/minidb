/* Errors reported to the user. One DbError lives per statement; the first
 * error set wins. `off` is a byte offset in the statement text; the
 * command line turns it into line and column of the whole input.
 *
 * Ownership: plain value type, no heap memory. */
#ifndef MINIDB_ERROR_H
#define MINIDB_ERROR_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct DbError {
    bool set;
    bool ran;              /* a function did not take a row's values: the statement had begun */
    const char *code;      /* static string, e.g. "syntax_error" */
    uint32_t off;          /* offset in statement text */
    char message[512];
    char hint[512];
} DbError;

/* No error, for somebody who drops what comes: the texts are not cleared as
 * by = {0}, which takes longer than most expressions do. */
static inline void db_error_none(DbError *e) {
    e->set = e->ran = false;
    e->code = NULL;
    e->off = 0;
    e->message[0] = e->hint[0] = '\0';
}

/* DbError.off for an error found while running (constraints, types):
 * the start of the statement (SPEC stage 9), filled in by db_execute. */
#define ERR_AT_STATEMENT UINT32_MAX

/* Builds a hint "did you mean 'x'? <what>: a, b, c" from candidate names:
 * the closest name within 2 edits, and up to 20 names listed. */
typedef struct NameHint {
    const char *want;
    const char *best[3]; /* the closest, if several are as close */
    int nbest, best_d;
    char list[400];
    size_t len;
    int count;
} NameHint;
void name_hint_init(NameHint *h, const char *want);
void name_hint_add(NameHint *h, const char *name);
/* "'a', 'b' or 'c'": the closest names, each between before and after. */
void name_hint_best(const NameHint *h, const char *before, const char *after, char *out, size_t size);
/* Sets err's hint; `what` names the list, e.g. "tables". */
void name_hint_set(NameHint *h, DbError *err, const char *what);

/* Sets the error unless one is already set. Returns false (for chaining). */
bool db_error(DbError *e, const char *code, uint32_t off, const char *fmt, ...)
    __attribute__((format(printf, 4, 5)));
/* Gives an error without a hint the generic hint of its code. */
void db_error_default_hint(DbError *e);
/* If the statement (it starts at start in text) failed over a word or
 * function that another database has: how that is said here (dialect.c). */
void db_error_dialect_hint(DbError *e, const char *text, size_t len, size_t start);
void db_error_hint(DbError *e, const char *fmt, ...)
    __attribute__((format(printf, 2, 3)));

#endif
