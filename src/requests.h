/* ./minidb --requests (SPEC stage 12): one JSON request per input line,
 * one answer line each (the same lines as --json):
 *   {"sql": S, "params": [..] | {..}}      one statement with values
 *   {"sql": S, "many": [[..], ..]}          once per set, all or nothing
 *   {"prepare": NAME, "sql": S}             checked now, run by name later
 *   {"run": NAME, "params" | "many": ..}    a prepared statement
 *   {"close": NAME}                         forgets it
 * A prepared statement keeps its text and the parsed statement is
 * prepared again when the schema changed (requests.c).
 *
 * Ownership: requests_run owns the prepared statements and frees them
 * before it returns; the Db and Output stay the caller's. */
#ifndef MINIDB_REQUESTS_H
#define MINIDB_REQUESTS_H

#include "exec.h"
#include "output.h"

/* Reads requests from fd until the input ends. */
void requests_run(Db *db, int fd, Output *out);

#endif
