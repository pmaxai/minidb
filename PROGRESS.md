# Progress
Updated: 2026-12-20 15:50 UTC

## Session
Focus: build | since: 2026-12-20 00:05 UTC | next: explore from 2026-12-21 00:05 UTC (first: residual 4-bit codes, EXPERIMENTS Ideas)
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | stage7 147/147 | full run 2579/2579 | checking build: no errors
(Stage 7 public tests arrived 2026-12-19 12:21 CET: all pass, every cosine
1.00000 (tools/stage7_cos.py). No public tests for stages 8–10. Stage 8:
window functions, fts5 tables, MATCH, t('q'), bm25/rank, highlight,
posting + forward index, top-k; stage 9: codes, positions, hints, schema,
--describe; stage 10: branches in memory and files.)
Benchmarks (full, 2026-12-20 15:49 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512 + VNNI + AMX; noisy, ±25%): vec_exact
0.030 s | vec_index_query 0.023 s (recall 1.0) | filter50 0.011 s |
filter1 0.016 s | index_build 0.24 s | index_insert 0.058 s | embed_query
minilm ~1 ms | embed_docs minilm 4.29 s, potion 0.027 s | keyword 0.025 s
| hybrid 0.25 s | load_rows 0.77 s (0.58 earlier) | pk_lookup 0.19 s |
index_lookup 0.60 s (0.47 earlier) | range 0.065 s | join3 0.057 s |
group_by 0.27 s | single_inserts 1.03 s | open_query 0.002 s | open_embed
0.016 s.

## Current task
Build session until the explore switch (2026-12-21 00:05 UTC): speed of
the other queries (next: GROUP BY reading the column copies, group_by
~0.26 s), then the Next list.

## Done (latest 10, newest first)
- Build session (2026-12-20 14:50-15:45 UTC), speed: ivf list-ordered
  int8 copies (vec_index_query ~0.021 -> ~0.018 s), byte copies for
  small-integer filters (vec_filter1 0.027 -> 0.020 s), aggregate steps
  without the general path and direct operands (group_by -28%);
  mutdiff swaps keywords/operators and covers stage 6; tools
  vec_parts.py; four measured tries not kept (EXPERIMENTS).
- Build session (2026-12-20 13:15-14:50 UTC): SQLite edges found by the
  new tools/mutdiff.py (public SQL tests with mutated literals vs
  sqlite3): GROUP BY N names result column N, ORDER/GROUP BY integer
  terms only within 32 bits, random free rowids after rowid
  9223372036854775807; next rowid = largest + 1 as SQLite (and its load
  regression fixed: INSERT 1M rows 3.2 -> 0.32 s); speed: slice
  aggregates from column copies (range 0.18 -> 0.055 s), integer
  arithmetic fast path (GROUP BY -12% instructions), read_vectors 1 MB
  buffer; new probes probe_constraints, probe_txn, probe_crash_big,
  tools/sql_parts.py.
- Build session (2026-12-20 11:50-13:00 UTC), speed: ivf queries
  (heap of list bounds instead of qsort, row position from the list,
  full int8 prefetch, bf16 centroid pass with error bounds, rows that
  pass read in batches of 4): vec_index_query ~0.042 -> ~0.023 s,
  filter50 0.028 -> 0.012 s; embed() batched in UPDATE SET, INSERT
  VALUES and SELECT/INSERT ... SELECT (200 texts ~0.9-1.2 -> ~0.5 s);
  embed pool robust to a busy core; join3 -18% (dense rowid probe);
  range -39% and index_lookup -18% instructions (exact index slices
  skip the WHERE test).
- Build session (2026-12-20 10:25-11:50 UTC), speed and robustness:
  load_rows ~0.95 -> ~0.61 s (INSERT literal rows as values, exact
  128-bit parse_double instead of strtod, enc_value in place, lexer
  class table; small-load instructions 1.68G -> 1.05G); embed() keeps
  recent results per model (fuzzer timeout 13 -> 3.7 s, hybrid -13%);
  embed pool waits only for helpers inside a job (busy core: 4-8 ->
  1.2-2.2 ms per embed). New checks: unittests/test_numparse (2.4M
  strings vs strtod), insert_literals.sql, embed_recent.sql.
- Build session (2026-12-20 09:50-10:25 UTC), correctness: error codes
  limited to the SPEC table (+ no_such_index); runtime type errors at the
  statement start; SQLite numeric edges (-9223372036854775809 real,
  -(9223372036854775808) integer, -0x8000000000000000 error, CAST text
  AS NUMERIC within 2^51, -2^63 reals stay real); new probes
  probe_numbers, probe_num_affinity, probe_cmp_affinity,
  probe_text_index (all 0 differ). Speed: pwritev page runs
  (vec_index_insert -10%), numeric compare fast path + no group hash
  without GROUP BY (range aggregates -20% instructions).
- Older entries: docs/history.md ("Done entries moved ...").

## Next (at most 10)
1. SQL not done (SQLite has it, SPEC does not list it): COLLATE NOCASE
   (column collations are parsed and ignored: silent BINARY), RETURNING,
   ON CONFLICT upsert, views, TEMP tables, printf/format, date/time and
   JSON functions, math functions (sqrt, pow, ...), char/unicode/concat.
2. Row order vs SQLite's planner, left: automatic covering indexes order
   ties by their extra columns; several covering indexes; IN lists on
   inner join levels (probe_join_order ~18 of 240 differ in order).
3. FTS5: `NEAR`/`^` inside NOT/OR (not in SPEC; probe_fts_topk 0-2 per 600).
4. embed: first embed() ~15 ms = tokenizer (4.4 ms, own thread) || tile
   packing (7-10 ms, memory-bound); a tile cache file was rejected (size
   checks count PATH-* files). Ideas: int8 Q/K/O (EXPERIMENTS).
5. Lookups: IN (SELECT …) index lookups; UPDATE … SET id = id + 1000 WHERE
   a > 0 (index on a): SQLite can hit a UNIQUE error midway, minidb not.
6. Joins: hash join when the inner level has no index; EXPLAIN QUERY
   PLAN lists one flat list (no subquery tree / parent ids).
7. Vector search: int8/4-bit copies and ivf lists are rebuilt after
   reopening (start + first vector query on 200k x 384: 0.38 s, of which
   the table load 0.19 s): persist them?
8. Tokenizer gap left: no canonical reordering after NFD.
9. Stage 5 leftovers: partial (WHERE) and expression indexes.
10. Branches in files: every branch is loaded at open (lazy on first USE).

## Parked (tried 3 times)

## Disputed tests
- Not a test: SPEC "SQL behaviour" says a REAL turned into text uses the
  shortest digits that read back; the tests are "generated from real
  SQLite" 3.52+ (they expect (0.1 + 0.2) || '' = 0.30000000000000004,
  which older SQLite prints as 0.3), and 3.52+ prints 15 digits if they
  read back, else 17 (1/3.0 -> 0.33333333333333332). minidb follows real
  SQLite since 2026-12-19.

## Reflection (latest only; older ones in docs/history.md)
2026-12-20 15:45 UTC, reflection 26 (10 commits after reflection 25;
build session).
- Deep checks: full checking run 2579/2579 (fresh minidb-check), fuzzer
  600 s (13662 runs, 0 problems), all 16 methods ok, sql_regress 87 ok; probes
  vec_index 7 seeds (dims 8/130/1000), vec_topk, filter_scan 5 seeds,
  colagg, aggregates, semi, index, join, difftest 0 differ; mutdiff with
  keyword/operator swaps (--ops) 8 seeds, ~41k statements: 0 differ but
  random rowids after 9223372036854775807.
- Gains: ivf list-ordered int8 copies (index queries -20..-30%
  in-process, build +7%), byte copies of small-integer columns for
  filters (vec_filter1 -26%), GROUP BY aggregate steps (-28%).
  Waste: four tries not kept (finger search in joins, 4-bit first for
  small filtered sets, deferred exact distances in ivf, full-row
  prefetch / AVX-512 int64 filter): each 10-20 min; the in-process
  alternating tools (tools/vec_parts.py, tools/sql_parts.py) decide
  faster than tests/bench.py on this noisy machine.
- Recurring: the int8 bounds are as wide as the gap between the 10th and
  ~50th nearest rows (ivf reads ~50-90 f32 vectors per query) and far
  queries read every int8 row: both want tighter codes per byte, i.e.
  the residual codes of the explore plan (codes of x - centroid fit the
  ivf lists naturally).
- Next 10 iterations: 1. explore from 2026-12-21 00:05 UTC: residual
  4-bit/int8 codes (hybrid far queries; ivf members); 2. GROUP BY per-
  query aggregate plan; 3. docs each run; 4. mutdiff/probes after every
  executor change.
