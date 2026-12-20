# Progress
Updated: 2026-12-20 12:00 UTC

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
Benchmarks (full, 2026-12-20 11:55 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512 + VNNI + AMX; noisy, ±25%): vec_exact
0.038 s | vec_index_query 0.047 s (recall 1.0) | filter50 0.024 s |
filter1 0.033 s | index_build 0.23 s | index_insert 0.056 s | embed_query
minilm ~1 ms | embed_docs minilm 4.59 s, potion 0.030 s | keyword 0.024 s
| hybrid 0.21 s | load_rows 0.64 s | pk_lookup 0.24 s | index_lookup
0.65 s (0.49-0.62 alternated) | range 0.21 s | join3 0.086 s | group_by
0.43 s (0.26-0.54 alternated) | single_inserts 1.13 s | open_query
0.002 s | open_embed 0.018 s.

## Current task
Build session: speed (load path done; next: malloc per row, batched
embed() in SELECT) and the Next list until the explore switch.

## Done (latest 10, newest first)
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
- Build session (2026-12-20 08:45-09:50 UTC): embed_docs_minilm 5.38 ->
  4.65 s (polynomial GELU, cubic softmax exp, K transposes, fused
  residual+LN); embed_docs_potion 0.042 -> 0.027 s (2 threads, f32 sums,
  word-wise hash, SQL text by memchr); vec_index_build 0.27 -> 0.22 s
  (argmax in the AMX write-back); load_rows -6% (lexer switch); ints
  without printf; SQL: CREATE TABLE AS, IS [NOT] DISTINCT FROM, LIMIT
  datatype mismatch, MATCH checked at bind, window misuse code.
- Speed, build session (2026-12-20 08:00-08:45 UTC): commits sync once
  (the meta page lists the pages written with checksums, checked at
  open; single_inserts 1.46 -> 1.07 s); first embed(): tokenizer thread,
  transposed tile packing, potion rows in place (fresh-process embed()
  minilm 17.2 -> 15.5 ms, potion 22.6 -> 8.7 ms). Measured, not kept:
  GELU rcp14 (-2.8%), IVF gather prefetch, THP/MAP_POPULATE.
- Robustness, build session start (2026-12-20 00:00-00:10): a PATH that
  cannot be opened answers io_error per statement (exit 0, as SPEC);
  a commit that cannot be written (disk full) changes nothing (Db
  reopened from the file); embed() splits [CLS]/[MASK]/... written in
  the text as HF tokenizers; tools probe_disk_full.py,
  probe_crash_branch.py (kills on a branch: 0 problems).
- Robustness (2026-12-19 22:30-23:30): limits that answer too_complex
  instead of crashing or exhausting memory: output 512 MB, text/blob 256
  MiB, statement memory 1.5 GB, queries nested 200 (parser) / 400
  (running), expression height 1000 incl. operator chains (100000 `+`
  overflowed the stack); MATCH chains past 64 operands built balanced
  (50000 ORs overflowed; results and bm25 = SQLite). New checks:
  tools/fuzz_file.py (damaged files: 560 runs, 0 problems), 20 extra
  kill-crash configs (240 rounds ok), ~60 pathological inputs in both
  builds. Speed: sq8 int8 dots with stored code sums (2 vpdpbusd per 64
  dims) + whole-row prefetch of 4-bit survivors (candidate pass far
  8.8 -> 6.9 ms, near 3.1 -> 2.4 ms).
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
2026-12-20 11:50 UTC, reflection 23 (32 commits after reflection 22;
build session, all public tests passing: speed and robustness).
- Deep checks: full checking run 2579/2579, sql_regress 78 ok, unit
  tests ok, test_all_methods 16 methods 648/648, difftest 8640 queries
  0 differ, fuzzer 600 s (12870 runs, 1 problem: a 30 s timeout, fixed
  by the embed() result cache), lexer old/new 5.9M tokens 0 differ.
- Gains: load_rows ~0.95 -> ~0.61 s in four measured steps (literal rows
  without Expr nodes, exact parse_double, enc_value in place, lexer
  table); embed() result cache (hybrid -13% honestly from repeats, the
  timeout input 13 -> 3.7 s); embed pool robust to a busy core (4-8 ->
  1.2-2.2 ms per embed under load); earlier in the run errors limited
  to the SPEC codes, SQLite numeric edges, CREATE TABLE AS, pwritev.
  Waste: fmt_i64 two-digit printing (-2.5%: below the bar), AMX kernel
  layout probes (no change; recorded as an embed exploration idea).
- Recurring: none in the tests. Timing noise (±25%) needs instruction
  counts (callgrind) or 3-5 alternations for every speed decision.
- Design: per-statement overhead ~11k instructions (pk lookup), half in
  parse/bind; AMX products at 30-40% of the TDPBF16PS peak are the next
  big embed lever (brgemm-style kernel), far vector queries the next
  big search lever (residual 4-bit codes).
- Trend (perf/results.csv, same machine): since 2026-12-19 23:30
  vec_exact 0.053 -> 0.038, keyword 0.035 -> 0.024, hybrid 0.28 -> 0.21,
  embed_docs minilm 5.1 -> 4.6, load_rows 1.10 -> 0.64 s; nothing slower
  beyond noise (group_by / index_lookup swing ±40% between runs).
- Next 10 iterations: 1. explore from 2026-12-21 00:05 UTC: residual
  4-bit codes; 2. then an AMX brgemm kernel (embed exploration);
  3. malloc per row in row_new/make_cell (load_rows ~10%); 4. a SELECT's
  embed(col) over many rows batched like INSERT (single texts run ~2.5x
  slower than batches); 5. docs at the end of each run.
