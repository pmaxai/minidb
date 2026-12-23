/* Area `statements`, method `ahead`: the statements that wait next in the
 * input are parsed by a second thread while the main session runs the one
 * before them (and waiting SELECTs run together as with `parallel`,
 * pipeline.h).
 *
 * Parsing needs no table, only the text and an arena. The text of a
 * waiting statement stays where it is in the reader's buffer until the
 * reader is asked for more than the statements it has whole (reader_peek,
 * reader_peek2), so the main loop asks for the trees of the next two
 * (ahead_ask) before it runs a statement, and takes each when its turn
 * has come (ahead_take): a tree not begun by then is not waited for (the
 * main thread parses as always, and so takes over when the second thread
 * falls behind), one that is being made is. Two, so that the second
 * thread need not wait for the main one between them. A statement whose
 * parse fails is parsed again by the main thread, which reports the
 * error.
 *
 * It pays where parsing is a large share of a statement: INSERTs of many
 * literal rows (a third of such a load). Statements shorter than
 * MINIDB_STATEMENTS_AHEAD_MIN bytes (default 4096) are not parsed ahead,
 * nor are SELECTs (quick to parse, and runs take them), nor statements
 * longer than 4 MB (their trees wait in memory); 0, for tests, parses
 * every statement ahead. Where the trees save the main thread nothing
 * (32 statements in a row that parse in microseconds, or a second thread
 * that gets no core) the next ones are left alone, 64 at first, twice as
 * many each time. The thread starts with the first statement asked for,
 * stays awake for 0.1 ms after a parse (waking it takes half a parse)
 * and sleeps otherwise.
 *
 * Ownership: ahead_new's object is freed by ahead_free (which stops the
 * thread); a tree taken is valid until ahead_done. One thread calls these. */
#ifndef MINIDB_AHEAD_H
#define MINIDB_AHEAD_H

#include <stdbool.h>
#include <stddef.h>

typedef struct Ahead Ahead;
struct Stmt;

/* NULL: another method, or the program may use one thread only. */
Ahead *ahead_new(void);
void ahead_free(Ahead *a);
/* Is this a statement to parse ahead: long enough, and not a SELECT?
 * (The input of such statements is read in larger pieces: reader_widen.) */
bool ahead_wants(const Ahead *a, const char *text, size_t len);
/* The statement at text waits in the input, as the next one (depth 1) or
 * the one after it (depth 2): its tree is wanted, if that pays. To be
 * called again for the same statement when it has come one nearer is
 * allowed (and does nothing). */
void ahead_ask(Ahead *a, const char *text, size_t len, int depth);
/* The statement at text, the next one of the last calls, is the one to
 * run now: once for every statement the main loop gets. Its tree, if it
 * was asked for and parsed without an error; else NULL: the caller
 * parses. */
struct Stmt *ahead_take(Ahead *a, const char *text, size_t len);
/* The statement whose tree was taken has run (or will not). */
void ahead_done(Ahead *a);
/* The statements asked for will be read by someone else, or the reader's
 * buffer may move (a run of SELECTs, the end): the second thread reads no
 * text after this until the next ahead_ask. */
void ahead_settle(Ahead *a);
/* MINIDB_STATEMENTS_TRACE: one line on standard error at the end. */
void ahead_trace(const Ahead *a);

#endif
