/* ./minidb --requests (SPEC stage 12): one JSON request per input line,
 * one answer line each (the same lines as --json):
 *   {"sql": S, "params": [..] | {..}}      one statement with values
 *   {"sql": S, "many": [[..], ..]}          once per set, all or nothing
 *   {"prepare": NAME, "sql": S}             checked now, run by name later
 *   {"run": NAME, "params" | "many": ..}    a prepared statement
 *   {"close": NAME}                         forgets it
 *   {"auth": TOKEN}                         for the server's TCP clients
 * A prepared statement keeps its text and the parsed statement is
 * prepared again when the schema changed (requests.c).
 *
 * Ownership: a Req owns its prepared statements (requests_close); the Db
 * and Output stay the caller's. */
#ifndef MINIDB_REQUESTS_H
#define MINIDB_REQUESTS_H

#include "exec.h"
#include "output.h"

/* Reads requests from fd until the input ends. */
void requests_run(Db *db, int fd, Output *out);

/* One client's requests, line by line (server.c). */
typedef struct Req Req;
Req *requests_open(Db *db, Output *out);
void requests_close(Req *r);
void requests_line(Req *r, const char *line, size_t n);
/* {"auth": token} is answered by check (without it: always {"ok": true}). */
void requests_auth(Req *r, bool (*check)(void *ud, const char *token, size_t n), void *ud);
/* Is the request in line one that takes no time (a prepared statement
 * whose last run took none)? */
bool requests_quick(const Req *r, const char *line, size_t n);
/* An error answer that is not about a statement. */
void requests_refuse(Output *out, const char *code, const char *message, const char *hint);

#endif
