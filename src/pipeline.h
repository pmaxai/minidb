/* Area `statements`, method `parallel`: SELECTs that wait in the input
 * together run on several sessions at once, answers in input order.
 *
 * A client that does not wait for answers (a script piped in, a batch of
 * queries) leaves complete statements in the input while one runs. For
 * statements that only read, the order they run in shows only in the
 * order of their answers. So a run of waiting SELECTs is handed to reader
 * sessions (exec.h "Sessions that only read"), one thread each, with the
 * main thread as many as threads_max(); every answer is printed when all
 * before it are.
 * Anything else ends the run: it is executed by the main session alone,
 * after everything before it, and what follows sees its effect.
 *
 * Who does what: the main thread reads the input and hands statements out
 * (pipeline_run); when there is none to hand out it runs one itself, on a
 * reader session of its own, so nothing waits for a sleeping thread to
 * wake. The main session runs nothing meanwhile: the tables do not change
 * under the readers. A reader that meets a statement it may not
 * run (not a SELECT after all, or one that needs the main session's own
 * state) gives it back: the run ends, and that statement and the ones
 * after it are run by the main session in order.
 *
 * When: only when it pays. The main loop times the SELECTs it runs itself
 * (pipeline_note); a run starts when two wait and the recent ones took
 * MINIDB_STATEMENTS_MIN_US microseconds or more (default 20; 0 = always,
 * for tests), and ends when its statements turn out shorter than half of
 * that, or wait for each other (one lock they all need). Never inside a
 * transaction, or with changes that wait for their commit (commits.h).
 * Tables that are not in memory are read from the file as far as a
 * statement needs them, by each session for itself; one that reads all of
 * a table does so for all of them (store_ready).
 * Method `batched` (ahead, and this): the answers of a run go to the client
 * in batches. Every answer handed to the system wakes the client, and with
 * all cores running statements it wakes on one of them: in the benchmark
 * harness a block of 50 searches took 6.3 ms, 5.0 with its answers
 * written together (the engine alone: 4.0). But an answer the client
 * could have read while the engine still works is work left for the end,
 * so a batch is as large as the statements are long (one answer for every
 * 4 us a statement of the run takes, at least 4): an answer waits for at
 * most MINIDB_STATEMENTS_BATCH others (default 64) or
 * MINIDB_STATEMENTS_BATCH_US microseconds (default 4000; looked at when a
 * statement ends), and never when no statement waits to be begun (a core
 * is free for the client then, or will be), when the statements of the
 * run take that long themselves, or when the main thread goes to wait for
 * input or answers. The answers are written by one thread at a time,
 * without the lock the others need.
 * The input pipe is widened (reader_widen) at the first read that comes
 * back full, so the client's writer is done at once instead of waking for
 * every 64 KB the engine takes.
 * MINIDB_STATEMENTS=serial switches the method off;
 * MINIDB_STATEMENTS_TRACE=1 prints what was done at the end (2: also the
 * statements given back).
 *
 * Ownership: pipeline_new's object is freed by pipeline_free (which stops
 * the threads); the Db and the Output stay the caller's. */
#ifndef MINIDB_PIPELINE_H
#define MINIDB_PIPELINE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "exec.h"
#include "output.h"
#include "reader.h"

typedef struct Pipeline Pipeline;

/* NULL: the method is serial, or the program may use one thread only. */
Pipeline *pipeline_new(Db *db, Output *out);
void pipeline_free(Pipeline *p);
/* Method batched: answers in batches (the caller's reader then widens its
 * input: StmtReader.widen_full). */
bool pipeline_batches(const Pipeline *p);
/* MINIDB_STATEMENTS_TRACE=1: one line on standard error about what was done. */
void pipeline_trace(const Pipeline *p);

/* May the statement be run by a reader session (by its first words)? */
bool pipeline_candidate(const char *text, size_t len);
/* What the main loop does with the statement it is about to run:
 * PL_PLAIN: runs it. PL_TIMED: runs it and tells how long it took
 * (pipeline_note, nanoseconds from pipeline_now). PL_RUN: a run may pay:
 * if another statement waits behind it (reader_more) and the readers can
 * have the tables now (pipeline_ready), pipeline_run; else as PL_TIMED. */
typedef enum { PL_PLAIN, PL_TIMED, PL_RUN } PipelineLook;
PipelineLook pipeline_look(Pipeline *p, const char *text, size_t len);
bool pipeline_ready(Pipeline *p);
/* Before the main thread waits for input: starts the readers' threads now
 * (about 0.1 ms, once) when the program has worked for 5 ms or more and
 * more input may come, so that the first run does not begin with it. */
void pipeline_idle(Pipeline *p, const StmtReader *rd);
void pipeline_note(Pipeline *p, int64_t ns);
int64_t pipeline_now(void);

/* Runs the statement in *text and the candidates that wait after it.
 * Returns like reader_next: true with a statement that was read and not
 * run (the caller runs it or starts the next run with it), false at the
 * end of the input. */
bool pipeline_run(Pipeline *p, StmtReader *rd, const char **text, size_t *len, int *line, int *col);

#endif
