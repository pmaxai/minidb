/* Commits of waiting statements together (area commits).
 *
 * A client that sends many statements without waiting for the answers (a
 * script on standard input) leaves the next ones waiting in memory while
 * one runs. Method grouped (default): a short INSERT, UPDATE or DELETE
 * outside a transaction then does not write the file itself when another
 * one is waiting; the file's lock is kept, its answer is held back, and
 * the last of the group (after about 2 ms, or before any other kind of
 * statement) writes all their changes as one commit. The answers are
 * printed once that is on disk: a printed line is durable, as always.
 * Each statement stays a transaction of its own (one that fails changes
 * nothing, the others stay); if the group cannot be written, every one of
 * its statements answers with that error. Method single: a commit each.
 *
 * The server's sessions have their own way (hub_commit.c).
 *
 * Ownership: Db.group owns the lines held back; commits_free. */
#ifndef MINIDB_COMMITS_H
#define MINIDB_COMMITS_H

#include "exec_int.h"

/* The start of a statement: the group is written first if st (NULL: it
 * could not be parsed) cannot join it. */
void commits_enter(Db *db, const Stmt *st, Output *out);
/* st has changed something and is about to commit: true if that is left
 * to a later statement. slow: it took a way that writes the file itself. */
bool commits_put_off(Db *db, const Stmt *st, bool slow);
/* Commits what the running statement and the group before it changed; the
 * answers held back are printed (as errors, if that fails) by
 * commits_answer: the caller gives back the file's lock first. */
bool commits_now(Db *db, const Output *out, DbError *err);
/* The end of a statement (after store_end), its answer pending in out: held
 * back while the group is open, else printed. changed: its changes wait for the group. */
void commits_answer(Db *db, Output *out, bool changed, int line, int col);
void commits_free(Db *db);

#endif
