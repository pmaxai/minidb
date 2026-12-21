# Progress
Updated: 2026-12-21 09:20 UTC

## Session
Focus: build | since: 2026-12-21 07:30 UTC (explore session ended 15 min early: stages 15/16 arrived) | next: explore from 2026-12-22 07:30 UTC
Experiment in progress: none (exp/storage-shared merged; work goes on on main)
Last run: unfinished: stages 15, 16 and stage 14 memory, on branch exp/storage-shared (merge to main when all stages pass)

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | stage7 147/147 | stage8 1221/1221 | stage9 101/101 | stage10 469/469 | stage11 426/426 | stage12 210/210 | stage13 1155/1155 | full run 6388/6388 | checking build: no errors | stage15 135/135 | stage16 92/92 | stage14 tests/edge.py: portable, threads, memory ok (also --gb 4), baseline/arm64 skipped (no qemu)
(SPEC stages 11-14 and public tests for stages 8-13 arrived 2026-12-20.
Stage 11: PRAGMA done, but the ivf search is still exact at every
target: approximate search with recall-driven settings is the next
exploration; vec1m benchmarks not run yet. Stage 13 complete,
key COLLATE included.)
Benchmarks (full, 2026-12-20 19:20 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512 + VNNI + AMX; noisy, ±25%): vec_exact
0.028 s | vec_index_query 0.015 s (recall 1.0) | filter50 0.008 s |
filter1 0.013 s | index_build 0.20 s | index_insert 0.041 s | embed_query
minilm ~1 ms | embed_docs minilm 4.18 s, potion 0.025 s | keyword 0.025 s
| hybrid 0.20 s | load_rows 0.51 s | pk_lookup 0.15 s | index_lookup
0.42 s | range 0.051 s | join3 0.039 s | group_by 0.086 s |
single_inserts 0.94 s | open_query 0.001 s | open_embed 0.014 s |
pk_lookup_prepared 0.17 s (= text: harness-bound; 2026-12-20 21:10 UTC).
vec1m (full: 1M x 384, file, 50 queries, 2026-12-21 00:00 UTC): scan
0.68-0.78 s | build 1.35 s | r95 0.024 / f10 0.030 / f1 0.056 / f01 0.041
| r99 0.023 / 0.031 / 0.028 / 0.011 | exact 0.021 / 0.030 / 0.029 / 0.011
(recall 1.0 everywhere; r95 f1/f01 include the first fill of a column
copy). SPEC: r95 10x, r99 3x faster than exact (vs the scan: yes; vs exact
ivf: no, both use the same walk); f01 now faster than unfiltered.

## Current task
Tables, indexes and vectors read from the file when needed: (1) lazy rows
(a table's leaves read when their rows are touched), (2) indexes and
int8 vector codes stored in the file, so that a fresh process answers
an index lookup or a vector search without reading the table.

## Done (latest 10, newest first)
- 2026-12-21 09:20 UTC: stage 14 memory: MINIDB_MEMORY limit (bigmem.c,
  rowmem.c): rows and cache arrays beyond it live in an unlinked, mapped
  temporary file. 5.5 GB file: open + lookup 3 ms / 16 MB, full scan with
  MINIDB_MEMORY=64 63 MB of own memory. length() 8x faster on ASCII.
- 2026-12-21 08:45 UTC: stage 16 (./minidb serve): hub.c, server.c,
  rows.c (row arrays shared by table versions), cacheset.c, store_write.c
  (docs/STORAGE.md "The server"). Bench quick: lookup 50 us median, 8
  clients 2-3x of one, commits 8 clients 1.8-3.5x. tools/probe_server.py
  clean with the thread and address sanitizers.
- 2026-12-21 08:15 UTC: stage 15 (several processes) on a new storage
  layer: file format 2 (free list in the file, page births, fcntl locks,
  mmap reads, nothing walked at open), tables read when first used, only
  rewritten leaves after other processes' commits, change logs instead of
  snapshot arrays, exact page accounting with branches (PRAGMA
  integrity_check, tools/probe_procs.py: 115 random rounds, 0 problems).
- Explore session (2026-12-20 23:45 UTC-): stage 11 approximate search
  (ivf_probe: build-time recall curve, nprobe per target/filter depth,
  coarse-group candidates) kept as a method but no faster than the
  exact bounded walk on clustered data (EXPERIMENTS). Merged on the way:
  int8 copy before the ivf build (reopen walk 1288 -> 365 us), filtered
  top-k through the index from 5% (10% filter 0.121 -> 0.043 s), 16-bit
  column copies (0.1% filter 0.035 -> 0.011 s), parallel first fill of
  column copies (41 -> 25 ms); tools/vec_recall.py.
- Build session (2026-12-20 22:10-23:00 UTC): stage 13 collations done
  (NOCASE/RTRIM on columns, expressions, index and UNIQUE key columns;
  SQLite's collation rules in bind; collated covering walks in SQLite's
  index order; tools/collatediff.py 0 differ) -> stage13 1155/1155;
  stage 14: ./build.sh portable and MINIDB_THREADS (threads.c, no 8-thread
  cap) pass tests/edge.py; printf NULL when nothing appended. Speed
  steps: no-WHERE vector top-k skips per-row branches (scans ~6.5%);
  two tries not kept (4-bit seeded cut, Clinger fast path).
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
- Older entries: docs/history.md ("Done entries moved ...").

## Next (at most 10)
1. Stage 11 speed (explore from 00:05 UTC): approximate vector search
   meeting the recall target (ivf with nprobe calibrated at build from
   sample queries, filters; 1M x 384 must be 10x faster than exact at
   0.95, 3x at 0.99; build <= 1 min/M on 8 cores); run the vec1m group.
2. Stage 14 memory: open a 4 GB file and answer a pk lookup in < 1 s
   and < 100 MB (tables read on demand: B-tree pages via mmap instead of
   loading every row at open), MINIDB_MEMORY for caches; NEON kernels.
   Portability: no qsort_r/fdatasync any more (sort_with, file_sync),
   AMX found by CPUID; CC=clang ./build.sh portable passes the quick
   tests here, but clang's -march=native fails on this CPU (avx10.1
   feature combination) - gcc is what build.sh picks.
3. pk_lookup_prepared: keep the parsed statement (copy the AST per run
   instead of parsing; Params as literal slots) and a JSON fast path for
   {"run": ...} lines: the SPEC wants 2x over text (now equal, both
   harness-bound ~3.4 us/line).
4. SQL not done: TEMP tables, json_patch/json_pretty, jsonb, SQLite's
   other pragmas (table_info...), row-value SET (a, b) = (...); GROUP BY
   DESC-reversal quirk with a key collation differing from the column's.
5. Lookups: IN (SELECT ...) index lookups; UPDATE ... SET id = id + 1000
   WHERE a > 0 (index on a): SQLite can hit a UNIQUE error midway.
6. Bulk load: rows encoded twice (insert, then add_change at commit);
   parse_double fast paths gave nothing measurable (EXPERIMENTS).
7. Vector search after opening a file: the ivf is rebuilt at the first
   query (1M x 384: first query ~3 s incl. loading 2 GB), now with the
   int8 copy (steady 3.0 -> 0.58 ms/query); persist/mmap ivf and codes
   (stage 14), loading 1M vectors peaks at 4.1 GB (read_vectors temp
   table + rows).
8. Views re-run their query per use; INSERT ... SELECT streams nothing
   (all rows buffered, then stored: memory for 1M vectors).

## Parked (tried 3 times)

## Disputed tests
- Not a test: SPEC "SQL behaviour" says a REAL turned into text uses the
  shortest digits that read back; the tests are "generated from real
  SQLite" 3.52+ (they expect (0.1 + 0.2) || '' = 0.30000000000000004,
  which older SQLite prints as 0.3), and 3.52+ prints 15 digits if they
  read back, else 17 (1/3.0 -> 0.33333333333333332). minidb follows real
  SQLite since 2026-12-19.

## Reflection (latest only; older ones in docs/history.md)
2026-12-20 23:00 UTC, reflection 29 (29 commits after reflection 28:
stages 11-14 build session).
- Deep checks: full checking run 6161/6161, fuzzer 600 s (16541 runs, 0
  problems), unit tests 11/11; mutdiff stages 1,2,4,5,6 and 13 0 differ
  (except sqlite-only/minidb-only names); collatediff, jsondiff,
  datediff, printfdiff 0 real differences; edge.py portable + threads ok.
- Gains: the new stages 11-13 went from 0 to 100% of the public tests in
  one session by rebuilding SQLite's behaviour per area with a
  differential tool each (printf, date, json, collate): every tool found
  bugs the public tests did not. Waste: two speed steps with nothing
  measurable (the 2-core machine's noise is ~10%, so <5% gains need
  callgrind or in-process A/B, not wall time).
- Recurring: SQLite's plan-dependent choices (which row represents a
  group, covering-index walk order) came back with collations; the
  collated walk now sorts by the key's collation like SQLite's index.
- Design: stage 14 memory (open 4 GB without reading it) conflicts with
  "load every table at open": tables must become B-tree pages read on
  demand (an mmap'd page cache with row decode on access), a storage
  exploration of its own; stage 11 needs approximate ivf (next session).
- Next: 1. explore session from 00:05 UTC: stage 11 approximate search
  (ivf nprobe from the target, calibrated at build; filters); 2. then a
  storage exploration for stage 14 memory; 3. prepared statements
  without parsing.
