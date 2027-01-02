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
#include "reader.h"

typedef struct Db Db;

Db *db_open(const char *path, char *errbuf, size_t errlen);
void db_close(Db *db);
/* Before waiting for input on fd: outside a transaction, lets go of the
 * file generation read last, which is kept between statements that arrive
 * together (its pages cannot be reused by others until then). When nothing
 * comes for a moment, stores the indexes that were made (a large one takes
 * a while: not between two statements). */
void db_idle(Db *db, int fd);
/* How to find out whether more statements come (reader_left): work that
 * only they would gain from is left out at the end, and what a load leaves
 * to do waits for the end of the load. */
void db_set_left(Db *db, InputLeft (*left)(void *ud), void *ud);
/* After the last statement: stores what still waits for that. */
void db_done(Db *db);
/* An in-memory Db whose statements all fail with internal_error, message why
 * (db_open's message, which names the file): the input is still read,
 * one line per statement, exit code 0. */
Db *db_open_failed(const char *why);
/* --branch NAME: makes NAME the current branch; false with a message in
 * errbuf if there is no such branch. */
bool db_use_branch(Db *db, const char *name, char *errbuf, size_t errlen);
/* --describe: one JSON line describing the database (branch, models,
 * tables with rows, columns, indexes incl. vector index metric/method). */
bool db_describe(Db *db, FILE *f);

/* Runs one statement. `line`/`col` give the position of text[0] in the
 * whole input (for error positions). Prints exactly one result unless the
 * text holds no statement. */
void db_execute(Db *db, const char *text, size_t len, int line, int col, Output *out);
/* The same for a statement parsed elsewhere from this text (ahead.h): st
 * and its arena are the caller's and stay until the call returns. */
struct Stmt;
void db_execute_parsed(Db *db, struct Stmt *st, const char *text, size_t len, int line, int col, Output *out);
/* The same with values for the statement's parameters (NULL: none). */
struct Params;
void db_execute_params(Db *db, const char *text, size_t len, int line, int col, const struct Params *params,
                       Output *out);
/* The same with the statement kept parsed (prep.h; NULL: parse text). */
struct Prep;
/* For the next statement: its commit may be confirmed later (hub.h). */
void db_may_defer(Db *db);
/* Before a statement runs: the one after it, when that has arrived already
 * (NULL: no). Short changes that wait together are written together, their
 * answers printed after that (commits.h). */
void db_next_is(Db *db, const char *text, size_t len);
/* … is there any use in telling (a file, method grouped)? */
bool db_groups_commits(const Db *db);
void db_execute_prep(Db *db, struct Prep *prep, const char *text, size_t len, const struct Params *params, Output *out);
/* An INSERT of one row run for n sets of values as one statement; false:
 * it cannot be, or failed (nothing was changed): run them one by one. */
bool db_execute_rows(Db *db, struct Prep *prep, const char *text, size_t len, const struct Params *sets, int n,
                     Output *out);
/* Checks one statement for --requests "prepare" without running it:
 * parses it (parameters as NULL), runs a query dry (names bound, no
 * rows), checks the table of INSERT/UPDATE/DELETE. Prints {"ok": true}
 * or the error. */
void db_prepare_check(Db *db, const char *text, size_t len, Output *out);
bool db_in_transaction(const Db *db);

/* ---- Sessions that only read (pipeline.h) ----
 * A reader is a session in memory whose catalog holds references to the
 * tables of a main session for a while (attach … detach); meanwhile the
 * main session runs nothing, so the tables stay as they are, and several
 * readers on threads of their own answer SELECTs over them as the
 * server's sessions do (rows_threaded, cacheset.h). */
Db *db_reader_open(void);
/* May readers work on main's tables now? Not in a transaction, and only as
 * long as nobody has changed the file. Tables that are not in memory yet they
 * read from the file as main would, which keeps it as it is for them. */
bool db_reader_ok(Db *main_db);
/* The statement read now still sees what the readers were given (no other
 * process has committed since). */
bool db_reader_fresh(const Db *main_db);
void db_reader_attach(Db *reader, Db *main_db);
void db_reader_detach(Db *reader, Db *main_db);
/* Runs a SELECT and appends its answer to out's sink. False: the statement
 * is not one a reader may run (it writes, or needs the main session's own
 * state): nothing was done, out's sink is as before. */
bool db_execute_read(Db *reader, const char *text, size_t len, int line, int col, Output *out);
/* … false because it needs a large table whole that is still in the file: the
 * main session reads that on all cores, and the next ones have it. */
bool db_reader_wants_table(const Db *reader);

#endif
