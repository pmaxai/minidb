/* Executor: runs parsed statements against a database and writes results
 * to an Output.
 *
 * Ownership: Db is created by db_open and freed by db_close. Each call to
 * db_execute uses its own statement arena, reset at the end of the call. */
#ifndef MINIDB_EXEC_H
#define MINIDB_EXEC_H

#include <stddef.h>

#include "output.h"

typedef struct Db Db;

Db *db_open(const char *path, char *errbuf, size_t errlen);
void db_close(Db *db);

/* Runs one statement. `line`/`col` give the position of text[0] in the
 * whole input (for error positions). Prints exactly one result unless the
 * text holds no statement. */
void db_execute(Db *db, const char *text, size_t len, int line, int col, Output *out);

#endif
