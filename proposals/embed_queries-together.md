# Proposal: embed_queries together
Status: ready
Checked at: 4764de2 (merged with main at bd282b1; the commit after it changes only this file and adds the new probe to `tools/gate_probes.sh`)
Switch: MINIDB_EMBED_QUERIES=together (new) | single (what main does); asks to become the default: yes (on this branch it is: first in `methods.c`)

## Idea
A short text's time in the transformer model is partly reading the weights: 10.6 MB of
minilm's in 8 bits come from the third-level cache at about 12 bytes a cycle whatever the
text. Alone on one thread a text of 6 words takes 0.43-0.67 ms here; in a pass of 16
texts each takes 0.21 ms (one thread, best of 40: 8 rows 0.43-0.67 ms, 64 rows 1.76,
128 rows 3.3-3.9; a row costs what a row of a long text costs, 26-30 us). An INSERT of
many texts makes such passes already. Queries do not: a client that sends 20 statements
`SELECT … embed('six words') …` at once (the benchmark `embed_query_minilm`, a batch of
searches by text) gets 20 passes over the weights, two side by side on two cores
(methods parallel and batched of area statements).

Method together: when a run's statements are handed to its threads (pipeline.c), each
is looked through for `embed('text'[, 'model'[, 'purpose']])` with literal arguments
(two memchr for a statement without the word; else the lexer), and the texts are noted
(embed_ahead.c) unless their vectors are among the recent results. The first statement
that asks for a noted text makes all that wait, of its model, in one batch (bert.c
BertBatch: passes of whole texts, a share of the rows for each thread). A thread that
asks for a text of the batch meanwhile takes its share; the others find their vectors
among the recent results. The vectors are the same bits as made alone (rows are
independent in every product), so nothing shows but the time.

Approaches considered:
1. **Texts of waiting statements noted ahead, made by the first that asks (this).**
2. **A queue that embed() calls join** (the callers wait a moment for company): with two
   threads at most two texts ever wait together, and a lone query pays the wait. Not
   built.
3. **The statement path alone**: of 0.35-0.45 ms a query, the 384 numbers of the answer
   took 0.08 (exp/vector_text-digits, merged since), parsing and the rest 0.01; the model
   is the rest.
4. **Unusual, not built: a first layer by table.** Queries, keys and values of layer 0
   depend on (word piece, position) alone and could be kept per pair: 3 of the 36
   products, about 8%, for 30,000 x 512 possible rows.

## Results (2026-12-24 23:45 UTC, 2 cores, Intel Xeon 2.10 GHz with AVX-512 and AMX, KVM guest)
Main bd282b1 against this branch at 4764de2, the programs in turn. The machine is
uneven (see Risks); every row is one run of a tool.

`python3 tools/embed_query_ab.py -n 21 --models minilm [--queries 100] main=MAIN/minidb
together=./minidb single=./minidb,MINIDB_EMBED_QUERIES=single` (the timed part of
`embed_query_minilm`: new texts of 6 words, each a `SELECT embed(…)`, sent together; ms
per query, best / median):

| | main | this branch | this branch, single |
|---|---|---|---|
| 20 queries (the benchmark) | 0.346 / 0.395 | 0.224 / 0.300 (x1.31) | 0.353 / 0.396 |
| 100 queries | 0.293 / 0.314 | 0.219 / 0.268 (x1.17) | 0.304 / 0.330 |
| 20 queries, potion (nothing noted) | 0.064 / 0.079 | 0.055 / 0.074 | |
| 20 queries at 23:13 UTC (main without digits, this branch with) | 0.395 / 0.517 | 0.282 / 0.477 | |
| 100 queries at 23:13 UTC, the same | 0.370 / 0.440 | 0.264 / 0.390 | |

Whole processes (`python3 tools/ab.py -n 11 [--db t.db] --sql Q.sql MAIN/minidb
./minidb`; median (best) s; the outputs have the same md5):

| | main | this branch | |
|---|---|---|---|
| 2,000 x `SELECT embed('six words', 'minilm');` | 0.489 (0.461) | 0.308 (0.288) | x1.59 |
| 200 x `SELECT id, body FROM docs ORDER BY vec_distance_cosine(v, embed('five words')) LIMIT 5;` on a file of 3,000 texts | 0.098 (0.092) | 0.074 (0.068) | x1.31 |

Processor time of the 2,000 queries (user, both threads): 1.2-1.5 -> 0.9-1.1 s. They
make 67 batches of about 30 texts (the pipeline's window of 32 statements), all 67 by
two threads (MINIDB_EMBED_QUERIES_TRACE=1 prints the counts).

On the first machine of this run (Xeon 2.30 GHz, until 21:25 UTC, main 14e5dd2, before
the two finds of 22:40 in the log): 20 queries 0.364 / 0.385 -> 0.287 / 0.311, 100
queries 0.302 / 0.314 -> 0.216 / 0.245, 2,000 in a process 0.482 -> 0.286 s, the 200
searches 0.082 -> 0.055 s.

Other benchmarks, `python3 tools/ab.py -n 5 --bench
vec_index_query,vec_filter50,vec_filter1,keyword,hybrid` (full size, at 7082a38):
0.004 / 0.004, 0.002 / 0.002, 0.003 / 0.003, 0.011 / 0.012 (best 0.010 / 0.009), 0.009 /
0.008 s. The benchmark `hybrid` asks for texts whose vectors were made before its timed
part: nothing is noted there.

## Tests
At 4764de2:
- `tools/gate.sh`: ok with the default (together) and with `MINIDB_EMBED_QUERIES=single`
  (full run 6388/6388, checking build, unit tests, probes, sql_regress, quick checking
  run). The same at caf7117 and at 9ed2302 (earlier merges of main). One gate before
  (at 7082a38) stopped at `probe_cold.py --rounds 12 --seed 147916`, which fails the same
  way on main 14e5dd2 (see Risks).
- `tools/probe_embed_queries.py` (new): random scripts of statements that wait together
  (embed() of literals with and without model and purpose, the same text in several
  statements, quotes, texts of 300 words, empty texts, NULL, unknown models, arguments
  that are not literals, calls inside strings and comments, calls never reached,
  statements that fail, searches by embed(), statements that end a run, models loaded
  or not) through MINIDB_STATEMENTS=serial, together and single: the same bytes. A fixed
  script checks which calls are noted (5 of its 10 statements' calls). 30 rounds: 1106
  statements, 630 texts in 65 batches, 0 differ; `--bin ./minidb-check` 6 rounds and
  `--bin ./minidb-threads` 8 rounds: 0 differ, no report. It is in
  `tools/gate_probes.sh` now (8 rounds, and 2 on the checking build; that script alone
  passes at the commit after).
- `python3 tools/statements_diff.py --bin ./minidb-threads tests/stage7/*.test
  tests/stage8/*.test`: 84 scripts, 8292 lines, 0 differ, no race reported.
- `tools/test_all_methods.sh`: 35 methods ok, together and single 1820/1820 each.
- `CC=clang ./build.sh` ok, its quick run 1820/1820 and the probe (no gcc-12 here).
  `tools/warnings.sh src/embed_ahead.c src/embed.c src/bert.c src/pipeline.c
  src/methods.c`: none. `tools/macos.sh` ok. `tools/arm64.sh` 1820/1820.

## Changes
- `src/embed_ahead.c`, `src/embed_ahead.h` (new, 341 + 61 lines): the look through a
  statement, the noted texts, the batch, who joins it and who waits.
- `src/embed_int.h` (new), `src/embed.c` (+50 lines): what embed_ahead.c needs of a
  model (its encoder, token ids, recent results), and the question in embed_text after
  a miss among the recent results.
- `src/bert.c`, `src/bert.h` (+84 lines): BertBatch, a batch that several threads take
  passes from (the first passes leave a share of the rows for each thread still to
  come; weights are read in place, none are copied).
- `src/pipeline.c` (+21 lines): the look at hand-out, the end of a run, the trace line.
- `src/methods.c`: the area `embed_queries` with its two methods.
- `tools/probe_embed_queries.py` (new), `tools/gate_probes.sh` (two lines).
Nothing in the file format, `build.sh` or the core types.

## Risks and open points
- The gain depends on the machine: the batch saves the weights' passes (a quarter to a
  half of a short text's time), and its two halves need both cores at once. Here passes
  of the same rows take 3.5 or 6.5 ms from one minute to the next, on one thread as on
  two, so only runs made in turn compare; the medians above moved between x1.1 and x1.6.
  Since the finds of 22:40 together was slower than single or main in no run.
- A text noted and never asked for is made for nothing (an error before the call, a
  branch not taken): a short one costs a few rows of a pass. Texts over 8 KB (the limit
  of the recent results) are not noted.
- The first answer of a run waits for the whole batch (64 texts, 16 KB at most).
- Only runs of the pipeline note texts: one statement at a time, MINIDB_THREADS=1 and
  the server's sessions make their vectors as before.
- Batches are as large as the pipeline's window (32 statements, about 250 rows: two
  passes of 125). A larger window would save a little more (the weights are 10% of such
  a pass); not tried, the window is the statements area's.
- A find for main, not from this branch: `python3 tools/probe_cold.py --bin ./minidb
  --rounds 12 --seed 147916` fails on main 14e5dd2 as here: "seed 147922 batch 15:
  SELECT id, n FROM a WHERE id > 3124.0 OR n = 7 ORDER BY n DESC, n LIMIT 3", cold
  `[[3321, 999], [4321, 999], [5321, 999]]`, warm `[[7321, 999], [6321, 999], [5321,
  999]]` (rows equal in the sort key come in another order from the file).

## Log (newest first)
2026-12-24 23:50 UTC: gates with the method on and off, all checks and the numbers at
4764de2 (main bd282b1, which has exp/vector_text-digits): ready.
2026-12-24 22:40 UTC: two finds in the timeline of 2,000 queries. A thread that asked
for a text while its batch was being prepared (the 35 us of token ids) slept until the
batch ended: half the batches were made by one thread. It is woken now when the batch
opens (67 of 67 batches by two threads). And the second thread took half of what was
left, then the rest: one pass each now.
2026-12-24 21:30 UTC: the machine was replaced under the run (Xeon 2.30 -> 2.10 GHz).
2026-12-24 20:50 UTC: the notes in a module of their own, models not loaded yet (the
statement that asks first loads it), texts made before not noted again, a trace line
(MINIDB_EMBED_QUERIES_TRACE=1), tools/probe_embed_queries.py.
2026-12-24 20:15 UTC: first version works: 2,000 queries in one process make 73-84
batches of about 30 texts, outputs the same bytes as main.
