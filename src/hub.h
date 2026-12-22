/* The hub: what the sessions of a server share (SPEC stage 16). Each
 * connection is a Db of its own with its own thread (server.c), like a
 * separate process in stage 15; Db.hub points here.
 *
 * States. A state is the committed content of all branches: a list of
 * Branch objects whose tables are never changed once they are in it
 * (Table versions share rows and caches, see rows.h, cacheset.h). There
 * are two: `durable`, what readers see, equal to the newest generation in
 * the file; and `head`, with the commits that still wait for the disk,
 * what the next writer starts from. A statement or transaction takes
 * references to the tables of a state (hub_begin) and so keeps its
 * snapshot without holding up anybody.
 *
 * Writing. One session at a time is the writer (after waiting at most
 * MINIDB_BUSY_TIMEOUT); the first one takes the file's write lock, which
 * the hub keeps while commits follow each other (but lets go when another
 * process waits for it). Statements outside a transaction run in a
 * transaction of their own (implicit_txn), so that tables are copied
 * before they change. A commit puts its tables into head, lets the next
 * writer go on, and then sees to it that head becomes durable: everything
 * new is written as one generation with one sync, for all commits in it
 * (group commit), by the session itself, or by the hub's thread while
 * others come (hub_answer). If that fails, all commits since the last
 * durable state fail, and so does the transaction being built on them.
 *
 * Other processes' commits are read when the hub does not hold the file's
 * write lock and a statement begins (as store.c does for one session).
 *
 * Ownership: hub_open's Hub is freed by hub_close, after all sessions
 * have been closed. */
#ifndef MINIDB_HUB_H
#define MINIDB_HUB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "error.h"
#include "strbuf.h"

typedef struct Db Db;
typedef struct Hub Hub;
struct Table;

/* Before the first further thread works on tables: what is chosen on first
 * use (function pointers, settings) is chosen now. */
void hub_choose_kernels(void);

Hub *hub_open(const char *path, char *errbuf, size_t errlen);
void hub_close(Hub *h);

/* A new session on branch main; close it with hub_session_close (which
 * rolls an open transaction back). */
Db *hub_session(Hub *h);
void hub_session_close(Db *db);
/* Answers sent by others. While one session's commit is being written, the
 * next ones could only wait for theirs. Instead they put their answer into
 * the hub's hands and go on to read the next request, and the hub's own
 * thread writes everything that has come, again and again, and sends the
 * answers when they are true: nobody has to be woken for it.
 *
 * db->may_defer (set for one statement) allows its commit to end that way;
 * db->deferred says that it did. Then hub_answer takes the answer (all of
 * out, which from `from` on is the statement's; it is empty afterwards), or
 * returns false: the caller sends it itself. hub_settle waits for all that,
 * before anything else is done with the session. */
bool hub_answer(Db *db, int fd, StrBuf *out, size_t from);
void hub_settle(Db *db);
/* minidb_sessions: id, branch, in_transaction, statements, idle_ms. */
struct Table *hub_sessions_table(Db *db);
/* Around each statement of a session (for minidb_sessions). */
void hub_statement(Db *db, bool begins);

/* ---- store.c's side ---- */
/* store_begin, store_end, store_catalog and store_commit of a session. */
bool hub_begin(Db *db, bool write, uint32_t off, DbError *err);
void hub_end(Db *db);
bool hub_catalog(Db *db);
bool hub_commit(Db *db, DbError *err);
/* The session forgot its tables (store_reset). */
void hub_reset(Db *db);
/* The writing statement about to run gets a transaction of its own. */
void hub_implicit(Db *db);
/* CREATE BRANCH name from branch parent, DROP BRANCH name, for the
 * writer: commits of their own. */
bool hub_branch_create(Db *db, const char *name, const char *parent, DbError *err);
bool hub_branch_drop(Db *db, const char *name, DbError *err);
/* PRAGMA integrity_check, for the writer: everything written, and nothing
 * being written until hub_check_end; db->view and db->branches are the
 * durable generation's. */
bool hub_check_begin(Db *db);
void hub_check_end(Db *db);

#endif
