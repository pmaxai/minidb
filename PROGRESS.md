# Progress
Updated: 2026-12-20 22:35 UTC

## Session
Focus: build | since: 2026-12-20 00:05 UTC | next: explore from 2026-12-21 00:05 UTC (first: vector_index approximate search for stage 11 recall targets, EXPERIMENTS Ideas)
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | stage7 147/147 | stage8 1221/1221 | stage9 101/101 | stage10 469/469 | stage11 426/426 | stage12 210/210 | stage13 1155/1155 | full run 6161/6161 | checking build: no errors | stage14 tests/edge.py: portable ok, threads ok, memory not yet (needs on-demand storage), baseline/arm64 skipped (no qemu)
(SPEC stages 11-14 and public tests for stages 8-13 arrived 2026-12-20.
Stage 11: PRAGMA done, but the ivf search is still exact at every
target: approximate search with recall-driven settings is the next
exploration; vec1m benchmarks not run yet. Stage 13: index-declared
COLLATE (CREATE INDEX i ON t(c COLLATE NOCASE)) still ignored.)
Benchmarks (full, 2026-12-20 19:20 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512 + VNNI + AMX; noisy, ±25%): vec_exact
0.028 s | vec_index_query 0.015 s (recall 1.0) | filter50 0.008 s |
filter1 0.013 s | index_build 0.20 s | index_insert 0.041 s | embed_query
minilm ~1 ms | embed_docs minilm 4.18 s, potion 0.025 s | keyword 0.025 s
| hybrid 0.20 s | load_rows 0.51 s | pk_lookup 0.15 s | index_lookup
0.42 s | range 0.051 s | join3 0.039 s | group_by 0.086 s |
single_inserts 0.94 s | open_query 0.001 s | open_embed 0.014 s |
pk_lookup_prepared 0.17 s (= text: harness-bound; 2026-12-20 21:10 UTC).

## Current task
Build session until 00:05 UTC: stage 13 collations (NOCASE/RTRIM in
columns, expressions, indexes, GROUP BY/DISTINCT/ORDER BY/min/max,
UNIQUE), then stage 14 checks (tests/edge.py).

## Done (latest 10, newest first)
- Build session (2026-12-20 20:46-22:10 UTC), the new stages 11-13
  (SPEC and public tests arrived 2026-12-20): PRAGMA vector_recall +
  EXPLAIN naming index/method/target; parameters (literals at parse)
  and ./minidb --requests (params/many/prepare/run/close); savepoints
  (stack of catalog snapshots, Table.txn_level); printf/format (SQLite's
  digit generation and tie quirk reverse-engineered vs sqlite3), math,
  char/unicode/concat…; date/time functions (SQLite's julian-ms model);
  JSON functions + json_each/json_tree (also lateral FROM t,
  json_each(t.col)); RETURNING; upserts; views (catalog tables with
  view_sql, persisted). stage9 reserved words + table hints. New tools
  printfdiff/datediff/jsondiff: 0 differ. Stages 1-12 100%, stage13
  96.6% (COLLATE left). Speed: reserved-word check made cheap after a
  strlen regression; pk text path +2% instructions (parser state).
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
- Older entries: docs/history.md ("Done entries moved ...").

## Next (at most 10)
1. Stage 11 speed (explore from 00:05 UTC): approximate vector search
   meeting the recall target (ivf with nprobe calibrated at build from
   sample queries, filters; 1M x 384 must be 10x faster than exact at
   0.95, 3x at 0.99; build ≤ 1 min/M on 8 cores); run the vec1m group.
2. Stage 13 COLLATE NOCASE/RTRIM (39 checks): comparisons, IN, BETWEEN,
   ORDER/GROUP BY, DISTINCT, min/max, UNIQUE, indexes; guard the fast
   paths (colindex narrowing, colcache text prefixes, aggscan) for
   non-BINARY columns.
3. Stage 14: ./build.sh portable (runtime dispatch AVX2/AVX-512/AMX),
   NEON kernels as methods, MINIDB_THREADS (all cores, no cap of 8),
   MINIDB_MEMORY, open a 4 GB file without reading it all (mmap'd
   tables): run tests/edge.py.
4. pk_lookup_prepared: keep the parsed statement (copy the AST per run
   instead of parsing; Params as literal slots) and a JSON fast path for
   {"run": …} lines: the SPEC wants 2x over text (now equal, both
   harness-bound ~3.4 us/line); parser +288 instr/statement since this
   run (Parser/Stmt larger, reserved-word table).
5. Requests: a many inside an open transaction uses a savepoint named
   minidb_many (a user savepoint of that name would clash).
6. SQL not done: TEMP tables, json_patch/json_pretty, jsonb, SQLite's
   other pragmas (table_info…), row-value SET (a, b) = (…).
7. Lookups: IN (SELECT …) index lookups; UPDATE … SET id = id + 1000
   WHERE a > 0 (index on a): SQLite can hit a UNIQUE error midway.
8. single_inserts (~100 us per commit): a WAL or table roots in the meta
   page = a storage exploration.
9. Vector search: int8/4-bit copies and ivf lists rebuilt after
   reopening (persist them? mmap them for stage 14).
10. Upsert conflict search scans the table per row (use the unique
   key's column index); views re-run their query per use.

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
