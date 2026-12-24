# Proposal: embed_queries together
Status: in progress
Checked at: -
Switch: MINIDB_EMBED_QUERIES=together (new) | single (what main does); asks to become the default: yes (on this branch it is: first in `methods.c`)

## Idea
A short text's time in the transformer model is reading the weights: 10.6 MB of
minilm's in 8 bits come from the third-level cache at about 12 bytes a cycle whatever
the text, 0.4 ms on one core, where the products of 9 rows need 0.15 ms. A batch reads
them once for all its rows; an INSERT of many texts does that already. Queries do not:
a client that sends 20 statements `SELECT … embed('six words') …` at once (the
benchmark `embed_query_minilm`, a batch of searches by text) gets 20 passes over the
weights, two side by side on two cores (method parallel of area statements).

Method together: when a run's statements are handed to its threads (pipeline.c), each
is looked through for `embed('text'[, 'model'[, 'purpose']])` with literal arguments
(two memchr for a statement without the word; else the lexer), and the texts are noted
(embed_ahead.c). The first statement that asks for a noted text makes all that wait in
one batch (bert.c BertBatch: passes of whole texts, an equal share of the rows for
each thread); a thread that asks for a text of the batch meanwhile works on it too; the
others find their vectors among the recent results. The vectors are the same bits as
made alone (rows are independent in every product), so nothing shows but the time.

Approaches considered:
1. **Texts of waiting statements noted ahead, made by the first that asks (this).**
2. **A queue that embed() calls join** (the callers wait a moment for company): with
   two threads at most two texts ever wait together, and a lone query pays the wait.
   Not built.
3. **The statement path alone** (measured on main 5037f68): of 0.35-0.45 ms a query,
   the 384 numbers of the answer take 0.08 (proposal vector_text-digits takes most of
   that), parsing and the rest 0.01; the model is the rest.
4. **Unusual, not built: a first layer by table.** Queries, keys and values of layer 0
   depend on (word piece, position) alone and could be kept per pair: 3 of the 36
   products, about 8%, for 30,000 x 512 possible rows.

## Results
None yet (first numbers with another job on both cores: 2000 queries in one process
1.45 -> 0.62-0.92 s).

## Tests
None yet. `tools/probe_embed_queries.py` (new): random scripts through serial,
together and single must print the same bytes.

## Changes
- `src/embed_ahead.c`, `src/embed_ahead.h` (new): the look through a statement, the
  noted texts, the batch and who joins it.
- `src/embed_int.h` (new), `src/embed.c`: what embed_ahead.c needs of a loaded model
  (its encoder, token ids, recent results), and the question in embed_text.
- `src/bert.c`, `src/bert.h`: BertBatch, a batch several threads take passes from.
- `src/pipeline.c`: the look at hand-out, the end of a run, a line of the trace.
- `src/methods.c`: the area.

## Risks and open points
- A text noted and never asked for is made for nothing (an error before the call, a
  branch not taken): short ones cost a few rows of a pass.
- The first answer of a run waits for the whole batch (64 texts, 16 KB at most).
- Only models that are loaded are looked ahead for, and only in runs of the pipeline.

## Log (newest first)
2026-12-24 20:15 UTC: first version works: 2000 queries in one process make 73-84
batches of about 30 texts (the pipeline's window), outputs the same bytes as main.
Next: numbers on a quiet machine (the float check of exp/vector_text-digits is using
both cores), the gate with the method on and off, the thread checker.
