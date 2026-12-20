# Progress
Updated: 2026-12-20 19:50 UTC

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
Benchmarks (full, 2026-12-20 19:20 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512 + VNNI + AMX; noisy, ±25%): vec_exact
0.028 s | vec_index_query 0.015 s (recall 1.0) | filter50 0.008 s |
filter1 0.013 s | index_build 0.20 s | index_insert 0.041 s | embed_query
minilm ~1 ms | embed_docs minilm 4.18 s, potion 0.025 s | keyword 0.025 s
| hybrid 0.20 s | load_rows 0.51 s | pk_lookup 0.15 s | index_lookup
0.42 s | range 0.051 s (0.035-0.041 in other runs) | join3 0.039 s |
group_by 0.086 s | single_inserts 0.94 s | open_query 0.001 s |
open_embed 0.014 s.

## Current task
Build session until the explore switch (2026-12-21 00:05 UTC): speed of
the other queries and SQLite edges from the probes, then the Next list.

## Done (latest 10, newest first)
- Build session (2026-12-20 19:30-19:50 UTC), housekeeping: window.c out
  of select.c, vcache_scan.c out of vcache.c, ivf_search.c out of ivf.c,
  parse_ddl.c out of parser.c (internal headers select_int.h,
  vcache_int.h, ivf_int.h); behaviour, plans and timings unchanged.
- Build session (2026-12-20 15:50-19:30 UTC): window frames (ROWS/RANGE/
  GROUPS, offsets, EXCLUDE) and aggregates as window functions; the
  column-copy analytic paths: GROUP BY 1-2 integer keys or a text key,
  numeric WHERE filters, index-ordered copies for slice aggregates,
  ORDER BY numeric col LIMIT k (group_by 0.27 -> 0.08 s; 3-8x on such
  queries); DISTINCT via integer/text sets (2-2.5x); VALUES rows without
  tokens + SSE2 statement splitting (load 0.70 -> 0.51 s); 4-bit vector
  pass 16 rows at a time; ivf gather prefetch; SQLite's GROUP BY tie
  order; length() stops at NUL. Five measured tries not kept.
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
   ties by their extra columns; several covering indexes; covering scans
   are skipped above 4096 rows (group_concat order differs then); IN
   lists on inner join levels (probe_join_order ~18 of 240 differ).
3. FTS5: `NEAR`/`^` inside NOT/OR (not in SPEC; probe_fts_topk 0-2 per 600).
4. embed: first embed() ~15 ms = tokenizer (4.4 ms, own thread) || tile
   packing (7-10 ms, memory-bound); a tile cache file was rejected (size
   checks count PATH-* files), f32 while packing gained nothing on 2
   cores. Ideas: int8 Q/K/O (EXPERIMENTS).
5. Lookups: IN (SELECT …) index lookups; UPDATE … SET id = id + 1000 WHERE
   a > 0 (index on a): SQLite can hit a UNIQUE error midway, minidb not.
6. single_inserts (~100 us per commit): 3-4 scattered page writes (the
   table and catalog paths copied on write) + meta + fdatasync; a WAL or
   table roots in the meta page = a storage exploration. EXPLAIN QUERY
   PLAN lists one flat list (no subquery tree / parent ids).
7. Vector search: int8/4-bit copies and ivf lists are rebuilt after
   reopening (start + first vector query on 200k x 384: 0.38 s, of which
   the table load 0.19 s): persist them?
8. Tokenizer gap left: no canonical reordering after NFD.
9. Stage 5 leftovers: partial (WHERE) and expression indexes; GROUP BY
   on an expression that is an int in some rows and an equal real in
   others: SQLite's group representative can have the other type.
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
2026-12-20 19:10 UTC, reflection 28 (14 commits after reflection 27;
build session).
- Deep checks: full checking run 2579/2579, fuzzer 600 s (20204 runs, 0
  problems), valgrind (memcheck) over stages 1-6: no errors; probes colagg (GROUP BY: 1-2 keys, text keys, numeric WHERE),
  range, group_order, branch_file, crash_branch, txn, dml, semi,
  filter_scan, point, strings, numbers, aggregates, difftest, funcdiff,
  mutdiff: 0 differ except known scan-order cases.
- Gains: aggregates from column copies now cover GROUP BY (1-2 integer
  keys, text keys), numeric WHERE filters and index slices in index
  order (group_by 0.27 -> 0.08 s, range 0.065 -> 0.035 s), VALUES rows
  without tokens (load 0.70 -> 0.52 s). Waste: five measured tries not
  kept (output batching, parse_double SWAR, f32 first embed, argmax
  chunks, 3 Lloyd rounds), ~15 min each; the in-process A/B tools
  decided them quickly.
- Recurring: SQLite's choice of representative row / scan order in
  edge cases (mixed int/real keys, covering scans of big tables).
- Design: the column-copy layer (colcache: kinds + numbers or text
  prefixes, ordered copies per index) is now the analytic engine; any
  further analytic speed belongs there (two-key text, DISTINCT, ORDER
  BY col LIMIT k from copies).
- Next: 1. explore from 2026-12-21 00:05 UTC: residual 4-bit codes
  (vector_scan); 2. keyword top-k pruning (block-max; NOT/prefix
  queries are 3-5x the others) as a later exploration; 3. docs.
