/* Executor: runs parsed statements against a database and writes results
 * to an Output.
 *
 * Ownership: Db is created by db_open and freed by db_close. Each call to
 * db_execute uses its own statement arena, reset at the end of the call. */
#ifndef MINIDB_EXEC_H
#define MINIDB_EXEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#include "output.h"

typedef struct Db Db;

Db *db_open(const char *path, char *errbuf, size_t errlen);
void db_close(Db *db);
/* Reads the database file's tables now (they are read lazily, before the
 * first statement that may use them). False with a message if corrupt. */
bool db_load(Db *db, char *errbuf, size_t errlen);
/* An in-memory Db whose statements all fail with internal_error, message why
 * (db_open's message, which names the file): the input is still read,
 * one line per statement, exit code 0. */
Db *db_open_failed(const char *why);
/* --branch NAME: makes NAME the current branch; false with a message in
 * errbuf if there is no such branch. */
bool db_use_branch(Db *db, const char *name, char *errbuf, size_t errlen);
/* --describe: one JSON line describing the database (branch, models,
 * tables with rows, columns, indexes incl. vector index metric/method). */
void db_describe(Db *db, FILE *f);

/* Runs one statement. `line`/`col` give the position of text[0] in the
 * whole input (for error positions). Prints exactly one result unless the
 * text holds no statement. */
void db_execute(Db *db, const char *text, size_t len, int line, int col, Output *out);
/* The same with values for the statement's parameters (NULL: none). */
struct Params;
void db_execute_params(Db *db, const char *text, size_t len, int line, int col, const struct Params *params,
                       Output *out);
/* Checks one statement for --requests "prepare" without running it:
 * parses it (parameters as NULL), runs a query dry (names bound, no
 * rows), checks the table of INSERT/UPDATE/DELETE. Prints {"ok": true}
 * or the error. */
void db_prepare_check(Db *db, const char *text, size_t len, Output *out);
bool db_in_transaction(const Db *db);

#endif
