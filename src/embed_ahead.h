/* Area `embed_queries`: the embed() calls of statements that wait in the
 * input together.
 *
 * A client that does not wait for answers sends several queries at once,
 * each with the text it looks for: `… ORDER BY vec_distance_cosine(v,
 * embed('lost parcel')) LIMIT 5;`. A short text's time in a transformer
 * model goes into reading the weights (10 MB of minilm's in 8 bits, at the
 * speed of the third-level cache), which one pass does for any number of
 * texts.
 *
 * Method `together` (the default): when the statements of a run are handed
 * to the threads that run them (pipeline.c), each is looked through for
 * embed('text'[, 'model'[, 'purpose']]) with literal arguments, and those
 * texts are noted. The first statement that asks for a noted text makes
 * all that wait, of its model, in one batch (bert.h BertBatch); a thread
 * that asks for one of them meanwhile works on the batch too, and the
 * others find theirs among the recent results. The vectors are the same
 * bits as made alone, and nothing else changes: a statement that never
 * asks (an error before, a branch not taken) only cost the batch its text.
 * Method `single` (MINIDB_EMBED_QUERIES=single): every statement makes its
 * own. MINIDB_EMBED_QUERIES_TRACE=1 prints at the end how many texts
 * were noted and made in how many batches.
 *
 * Ownership: noted texts are copied and belong to this module until made
 * or embed_ahead_clear. */
#ifndef MINIDB_EMBED_AHEAD_H
#define MINIDB_EMBED_AHEAD_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "embed.h"

/* Method together? */
bool embed_ahead_on(void);
/* sql: a statement that one of several threads will run soon. Notes the
 * texts of its embed() calls of literals, for transformer models (loaded
 * or not: the statement that asks first loads it). Reports nothing: what
 * is wrong with the statement, the statement says when it runs. */
void embed_ahead_scan(const char *sql, size_t len);
/* More statements are being looked through right now, or no more for the
 * moment: a thread about to make a batch waits for the rest of them (for
 * 0.1 ms at most). */
void embed_ahead_coming(bool more);
/* Forgets what is noted and not made. No thread may be in embed_text. */
void embed_ahead_clear(void);

/* For embed_text: are texts noted at all (without a lock)? */
bool embed_ahead_waiting(void);
/* The vector of text (prompt included) for m if it is noted: made now
 * with the others, or by the batch it is in. False: not noted. Never
 * called inside embed.c's turn. */
bool embed_ahead_take(LoadedModel *m, const char *text, size_t n, float *out);

/* Since the program began: texts noted, texts made in batches, batches,
 * and times a second thread worked on one. */
enum { EMBED_AHEAD_COUNTS = 4 };
void embed_ahead_counts(uint64_t out[EMBED_AHEAD_COUNTS]);

#endif
