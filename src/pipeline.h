/* Area `statements`, method `parallel`: SELECTs that wait in the input
 * together run on several sessions at once, answers in input order.
 *
 * A client that does not wait for answers (a script piped in, a batch of
 * queries) leaves complete statements in the input while one runs. For
 * statements that only read, the order they run in shows only in the
 * order of their answers. So a run of waiting SELECTs is handed to reader
 * sessions (exec.h "Sessions that only read"), one thread each, as many
 * as threads_max(); every answer is printed when all before it are.
 * Anything else ends the run: it is executed by the main session alone,
 * after everything before it, and what follows sees its effect.
 *
 * Who does what: the main thread reads the input, hands statements out
 * (pipeline_run) and runs nothing itself meanwhile, so the tables do not
 * change under the readers. A reader that meets a statement it may not
 * run (not a SELECT after all, or one that needs the main session's own
 * state) gives it back: the run ends, and that statement and the ones
 * after it are run by the main session in order.
 *
 * When: only when it pays. The main loop times the SELECTs it runs itself
 * (pipeline_note); a run starts when two wait and the recent ones took
 * MINIDB_STATEMENTS_MIN_US microseconds or more (default 20; 0 = always,
 * for tests), and ends when its statements turn out shorter than half of
 * that. MINIDB_STATEMENTS=serial switches the method off.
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
/* MINIDB_STATEMENTS_TRACE=1: one line on standard error about what was done. */
void pipeline_trace(const Pipeline *p);

/* May the statement be run by a reader session (by its first word)? */
bool pipeline_candidate(const char *text, size_t len);
/* Is a run worth starting with this statement (a candidate)? The caller
 * then asks reader_more: at least one more must wait. */
bool pipeline_wants(Pipeline *p);
/* Should the main loop time this candidate? Then it tells how long the
 * statement took (pipeline_note, nanoseconds). */
bool pipeline_times(Pipeline *p);
void pipeline_note(Pipeline *p, int64_t ns);
int64_t pipeline_now(void);

/* Runs the statement in *text and the candidates that wait after it.
 * Returns like reader_next: true with a statement that was read and not
 * run (the caller runs it or starts the next run with it), false at the
 * end of the input. */
bool pipeline_run(Pipeline *p, StmtReader *rd, const char **text, size_t *len, int *line, int *col);

#endif
