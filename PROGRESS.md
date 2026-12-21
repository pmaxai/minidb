# Progress
Updated: 2026-12-21 19:55 UTC

## Session
Focus: build | since: 2026-12-21 07:30 UTC | next: explore from 2026-12-22 07:30 UTC
Experiment in progress: none
Last run: unfinished: this run is still going; see Next

## Status
All public tests pass: stages 1-16, full run 6388/6388, also with the
checking build (stage14: tests/edge.py portable, threads, memory ok, also
--gb 4; baseline/arm64 skipped, no qemu; tools/arm64.sh 1820/1820).
Benchmarks: README.md has the table of the latest full run.

## Current task
Build session until 07:30 UTC: speed steps and probes; then the
vector_index exploration (Next 0).

## Done (latest 10, newest first)
- 2026-12-21 23:05 UTC: column indexes stay in use through appended rows
  (1M rows: lookup after an INSERT 4.6 ms -> 40 us). probe_index_tail.py.
- 2026-12-21 23:00 UTC: keyword index of a table read into memory made from
  the stored one; pair postings sorted at once: 0.45 -> 0.21 s (200k docs).
- 2026-12-21 22:40 UTC: column-copy filter answers kept per table version:
  vector search with a 0.1% filter 16 -> 7 ms (50 queries, 1M rows).
  substr() at the ends of 64 bits as SQLite (funcdiff).
- 2026-12-21 22:20 UTC: number columns of a table with vectors copied with
  its bulk load: first filtered searches (bench f1, f01) 45-60 -> 10-16 ms.
- 2026-12-21 21:25 UTC: hybrid search in a fresh process (ORs over LEFT
  JOINs name the rows; phrases from stored places) 160 -> 5 ms; first
  embed() of a process 18 -> 14 ms (bench open_embed).
- 2026-12-21 21:05 UTC: one word (or prefix, NOT) ORDER BY rank LIMIT k is
  a SIMD pass over count bytes and row lengths (fts_topk.c
  fts_rank_one_word): keyword bench 0.035 -> 0.016 s.
- 2026-12-21 20:30 UTC: keyword index in the file (fts_file.c, fts_cold.c):
  one process per MATCH in 200,000 documents 550 -> 8 ms, one INSERT per
  process 0.8 s -> 2 ms. tools/probe_fts_change.py --file.
- 2026-12-21 19:50 UTC: server: commits that wait are answered by the hub's
  thread (hub_commit.c, split off hub.c): 8 clients 2.5 -> 3.0x of one.
  tools/probe_server_full.py (disk full under a server).
- 2026-12-21 19:20 UTC: embed method bert_amx8, default (amx8.c, bert8.c,
  amx_attention.c; bert_pool.c split off): 8-bit weights and inputs, large
  inputs cut off: embed_docs_minilm 5.8 -> 2.9 s, a statement with a new
  8-word text 1.04 -> 0.61 ms, first embed() 17 -> 11 ms. Tools:
  samples.py (profiles without perf), ab.py, probe_embed_same.py.
- 2026-12-21 18:40 UTC: vector_scan method clusters, default
  (vclusters.c): exact searches without an index 9-24x faster, CREATE
  VECTOR INDEX after a load takes 20-40 ms; rows of large INSERTs in 2 MB
  chunks.
- 2026-12-21 17:10 UTC: vector search in files that were not read uses
  estimates and stored short codes (ivf_est_file.c, ivf_file.c: one process
  per query on 1M rows 27 -> 4.3 ms); index data stored when no input
  comes (db_idle). tools/probe_recall.py --file.
- 2026-12-21 16:35 UTC: caches kept up to date row by row (rowslots.c,
  ivf_sync.c, fts_build.c): search after one write in 200,000 rows: vector
  9-160 -> 0.8 ms, keyword 550 -> 0.65 ms; single UPDATE/DELETE without a
  pass over the rows. tools/probe_fts_change.py.
- 2026-12-21 15:35 UTC: ivf_est: filters tested inside the walk
  (ColTests), estimates from the lists' real means, relative to the middle
  of all centroids: recall groups below target 16 of 540 -> 1 of 720.
- 2026-12-21 13:20 UTC: vector_index method ivf_est (ivf_est.c, ivf_bits.c,
  ivf_walk.c, ivf_lists.c), default: approximate search below recall 1 that
  stops by an estimate of what is missing: hybrid 0.30 -> 0.074 s, vec1m
  r95/r99 a third faster; tools/probe_recall.py.
- 2026-12-21 11:20 UTC: large tables are not read whole any more: reads
  (cold.c: rowid terms, LIMIT, joins; blocks for one-time scans), vector
  and column indexes stored in the file (ivf_file.c, colidx_file.c),
  single INSERT/UPDATE/DELETE (cold_write.c). Fresh process on 1M rows:
  each about 5 ms (was 0.8-4 s). tools/probe_cold*.py, probe_vec_cold.py,
  small_limits.sh. exec.c and select.c split.
- 2026-12-21 10:30 UTC: stage 12 prepared statements keep their tree
  (prep.c, keyed.c: 300k lookups 1.07 -> 0.31 s), `many` as one INSERT;
  stage 14 NEON kernels (neon.c) checked on a model (tools/arm64.sh).
- 2026-12-21 09:20 UTC: stage 14 memory: MINIDB_MEMORY limit (bigmem.c,
  rowmem.c): rows and cache arrays beyond it live in an unlinked, mapped
  temporary file. 5.5 GB file: open + lookup 3 ms / 16 MB, full scan with
  MINIDB_MEMORY=64 63 MB of own memory. length() 8x faster on ASCII.
- Older entries: docs/history.md ("Done entries moved ...").

## Next (at most 10)
0. EXPLORATION 2026-12-22 (vector_index): SPEC stage 11 wants r95 10x and
   r99 3x faster than an exact search. Bench-like 1M (in-process, 21:40
   UTC): per query r95 236 us, exact (recall 1) 418 us, scan 900 us; f10
   r95 174 us vs exact 561; f1 144 vs 594. r95, r99 and exact read the
   SAME lists (6 of 2000, ~3370 rows: the data's clusters are split over
   5-7 lists), so stopping earlier cannot help; the cost inside is
   centroids 49 us, sign-code scans 64, refine ~50, exact distances 50,
   statement ~50. Ideas: EXPERIMENTS.md "Ideas", first entry.
2. ivf_file_load: take codes and statistics from the file, too; NEON for
   ivf_bits.c and ivf_bytes.c. Column indexes kept up to date row by row:
   1M rows with an index on k (2026-12-21 23:10 UTC): lookup 25 us, a
   lookup right after a single INSERT 6.4 ms (scan; the index is rebuilt
   only when wanted twice at one version), INSERT 0.58 ms, UPDATE 0.85 ms.
   Done 23:05 UTC for appends in autocommit (with_tail: 5 ms -> 40 us) and
   UPDATEs of other columns (8.4 ms -> 80 us); still a scan after a DELETE
   (20 ms: positions shift, column copies re-read) and after writes in a
   transaction (the table is cloned without its column indexes).
3. Hub sessions store no indexes yet (index data is written inside their
   commits).
4. SQL not done: TEMP tables, json_patch/json_pretty, SQLite's other
   pragmas (table_info...), row-value SET (a, b) = (...); GROUP BY
   DESC-reversal quirk with a key collation differing from the column's.
5. Lookups: IN (SELECT ...) index lookups; UPDATE ... SET id = id + 1000
   WHERE a > 0 (index on a): SQLite can hit a UNIQUE error midway.
6. INSERT ... SELECT buffers all rows before storing them.

## Parked (tried 3 times)

## Disputed tests
- Not a test: SPEC "SQL behaviour" says a REAL turned into text uses the
  shortest digits that read back; the tests are "generated from real
  SQLite" 3.52+ (they expect (0.1 + 0.2) || '' = 0.30000000000000004,
  which older SQLite prints as 0.3), and 3.52+ prints 15 digits if they
  read back, else 17 (1/3.0 -> 0.33333333333333332). minidb follows real
  SQLite since 2026-12-19.

## Reflection (latest only; older ones in docs/history.md)
2026-12-21 22:15 UTC, reflection 32 (keyword index in the file, one-word
ranking, hybrid search in a fresh process, first embed()).
- Deep checks: full checking run 6388/6388, fuzzer 600 s (10613 runs, 0
  problems), unit tests, arm64 1820/1820, probe_cold/probe_fts_change on
  small-limit builds, 300 damaged keyword-index files: all clean.
- Gains: timelines with clock_gettime in a copy of the code (first embed:
  faults and a 3-thread race for 2 cores, not compute); per-phase rdtsc
  counters; counting rows per phase (an r95 query reads 3367 rows, the
  same lists as the exact one). tools/spec_ratios.py, new: SPEC's
  relative speed rules from perf/results.csv.
- Waste: a test harness that wrote 50 statements of 8 KB answers without
  reading (pipe deadlock, 10 min); measuring while the fuzzer ran; two
  int8 variants of the r95 walk that the row counts would have ruled out.
- Failing: spec_ratios.py says stage 11's ratios fail (r95 1.3x exact
  where 10x is asked; f01 slower than none because the bench's single pass
  pays first-use costs: column copies 35-55 ms, list copies 0.5-3 ms each)
  and stage 12's prepared 2x (the bench's Python reader takes ~4 us per
  line, the engine 1.2 vs 0.8 us).
- Design: fits; first-use costs (copies built lazily) show in single-pass
  benchmarks and first queries: build them with the index or the load.
- Next: 1. exploration (07:30 UTC): r95 vs exact; 2. first-use costs of
  filtered vector search; 3. prepared requests faster in the engine; 4.
  keyword index from the stored one; 5. edge-case SQL against sqlite3.
