# Progress
Updated: 2026-12-22 10:50 UTC

## Session
Focus: explore (vector_index) | since: 2026-12-22 07:05 UTC (build tasks done or parked, so 25 min early) | next: build from 2026-12-22 15:05 UTC
Experiment in progress: exp/vector_index-pivot (started 2026-12-22 10:50 UTC: approach I, a second reference point per list (its farthest member) and each member's distance to it, so the exact walk skips members before their int8 bound)
Last run: unfinished: this run is still going; see Next

## Status
All public tests pass: stages 1-16, full run 6388/6388, also with the
checking build (stage14: tests/edge.py portable, threads, memory ok, also
--gb 4; baseline/arm64 skipped, no qemu; tools/arm64.sh 1820/1820).
Benchmarks: README.md has the table of the latest full run.

## Current task
Exploration vector_index (Next 0): A ivf_rank on exp/vector_index-rank
(first version measured: no clear gain, filtered searches slower), then B
(a level above the centroids). Measure in one process (tools/vq.py) and
with rdtsc phase counters in a scratch build (/tmp/exp1 style).

## Done (latest 10, newest first)
- 2026-12-22 10:30 UTC: exact vector search orders only the ~45 lists
  within its first bound of the k-th distance (ordering 137-169k -> 33-44k
  cycles a query at 1M, answers identical). Dropped: ivf_pq (PQ fast-scan,
  1.6x slower than ivf_rank), one search on two cores (wake-ups eat it).
- 2026-12-22 09:03 UTC: exact vector search: filters tested on the column
  copies before int8 bounds (vec1m_exact_f10 0.037 -> 0.019 s, f1 0.037
  -> 0.014); the centroid pass in 8 bits with rigorous bounds (139k ->
  71k cycles). Not merged (no gain): batched refine, exact walk reorder.
- 2026-12-22 08:10 UTC: ivf_rank is the default vector_index method
  (vec1m_r95 0.017 -> 0.012 s, r99 0.019 -> 0.014; build +30-85 ms); the
  1-bit scan 8 rows at a time (34 -> 25 cycles a row). Dropped: groups for
  the centroid pass (hybrid 5x slower).
- 2026-12-22 07:34 UTC: exploration vector_index: method ivf_rank (codes'
  bounds trusted to a calibrated scale below recall 1, rows ranked, exact
  distances for the best first): vec1m_r95 0.019 -> 0.014 s, build +0.27
  s; kept, not default. tools/vq.py, MINIDB_VTIME.
- 2026-12-22 06:34 UTC: PRAGMA table_xinfo (VIRTUAL/STORED kept in the
  file); listing pragmas read the file first (no rows as a first
  statement before); FILTER and DISTINCT on json_group_*; sum(count(*))
  is SQLite's prepare error; DESC kept on plain index columns.
- 2026-12-22 06:00 UTC: speed: the query's bit planes (3/6-bit codes)
  gathered 8 dimensions per multiply: planes 19.8k -> 9.7k instructions,
  r95 query (20k x 384) 47.0 -> 43.2 us CPU, same answers.
- 2026-12-22 05:51 UTC: schema names main.t / temp.t (also main.t.col,
  CREATE TABLE temp.t; errors as SQLite). unittests/sql/schema_prefix.sql.
- 2026-12-22 05:36 UTC: CREATE TEMP TABLE (not in the server yet);
  AUTOINCREMENT; STRICT tables; RIGHT / FULL JOIN as the last join.
- 2026-12-22 05:14 UTC: UPDATE ... FROM (last join row wins; 80 -> 40 ms);
  correlated subqueries keyed on a rowid look it up (2226 -> 25 ms).
- 2026-12-22 04:52 UTC: aggregate FILTER; last_insert_rowid(), changes(),
  total_changes(); MATERIALIZED, INDEXED BY, ANALYZE / VACUUM accepted.

## Next (at most 10)
0. EXPLORATION 2026-12-22 (vector_index): SPEC stage 11 wants r95 10x and
   r99 3x faster than an exact search. Bench-like 1M (in-process, 21:40
   UTC): per query r95 236 us, exact (recall 1) 418 us, scan 900 us; f10
   r95 174 us vs exact 561; f1 144 vs 594. r95, r99 and exact read the
   SAME lists (6 of 2000, ~3370 rows: the data's clusters are split over
   5-7 lists), so stopping earlier cannot help; the cost inside is
   centroids 49 us, sign-code scans 64, refine ~50, exact distances 50,
   statement ~50. Ideas: EXPERIMENTS.md "Ideas", first entry.
2. Column indexes after writes (1M rows, lookup 25 us): kept through
   appends, UPDATEs of other columns and clones (transactions, every server
   write: 300k rows, lookup after an INSERT 2.1 ms -> 63 us) and DELETEs
   (3.1 ms on 1M rows: one pass making the arrays again; a DELETE of one
   row costs 1.3 ms itself). After a DELETE the caches still compare all
   Row pointers once (memcmp; a journal of deleted positions would skip it).
   Also: ivf_file_load taking codes and statistics from the file; NEON for
   ivf_bits.c and ivf_bytes.c.
3. Hub sessions store no indexes yet (index data is written inside their
   commits).
4. SQL not done (found by trying everyday statements, 04:45 UTC):
   CREATE TRIGGER, WITHOUT ROWID tables (rows in key order), RIGHT /
   FULL JOIN not as the last join, TEMP tables in the server, a compound
   view's column types (SQLite: BLOB when the arms differ); GROUP
   BY DESC-reversal quirk with a key collation differing from the
   column's; compounds with a COLLATE term in ORDER BY or 4+ cores of
   mixed collations (probe_compound --coll 2 of 6400). Indexes on
   expressions / partial ones are no access path yet (their unique keys
   are kept through appends and in-place UPDATEs, made again after a
   DELETE).
5. Lookups: UPDATE ... SET id = id + 1000 WHERE a > 0 (index on a):
   SQLite can hit a UNIQUE error midway.
6. Memory of a 1M x 384 load: 2.9-3.0 GB anonymous at the peak (rows
   1.5 GB, then the int8 copies and the clusters made after the load);
   read_vectors maps its file since 02:00 UTC (load 4.5 -> 3.8 s).
7. REAL -> text: 3-7% of random doubles print differently from SQLite 3.53
   (tools/realtext.py; what SQLite does: EXPERIMENTS.md Ideas).
8. Window functions with text or 3+ keys still sort with compare_keys
   (integer keys: records since 02:57 UTC, 22 -> 10 ms on 50k rows).

## Parked (tried 3 times)

## Disputed tests
- Not a test: SPEC "SQL behaviour" says a REAL turned into text uses the
  shortest digits that read back; the tests are "generated from real
  SQLite" 3.52+ (they expect (0.1 + 0.2) || '' = 0.30000000000000004,
  which older SQLite prints as 0.3), and 3.52+ prints 15 digits if they
  read back, else 17 (1/3.0 -> 0.33333333333333332). minidb follows real
  SQLite since 2026-12-19.

## Reflection (latest only; older ones in docs/history.md)
2026-12-22 06:08 UTC, reflection 38 (SQL breadth, end of the build day).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (10076 runs, 0
  problems; a first try died when the checking build was made while it
  ran: never build `check` during a fuzz run); gate after every commit.
- Gains: features SQLite users reach for daily (UPDATE ... FROM,
  RIGHT/FULL JOIN, STRICT, AUTOINCREMENT, TEMP, schema names), each
  compared statement by statement with sqlite3; correlated rowid lookups
  2226 -> 25 ms; the query bit planes halved (r95 -8% CPU).
- Waste: a probe script committed without its import (the gate does not
  run tools/); one fuzz run lost (above); timing A/B by wall clock with a
  fuzzer on the other core (use callgrind instruction counts, then CPU).
- Recurring: features meeting the server's shared catalog (TEMP) and
  the access paths that bypass open_source (keyed.c) need their own
  checks; a new FROM property must be checked in keyed.c too.
- Design: fits. The per-query vector path still spends ~half outside the
  lists (centroids, planes, statement): the exploration should measure
  that split first.
- Next: 1. exploration 07:30 UTC (r95 10x exact); 2. WITHOUT ROWID;
  3. triggers; 4. correlated subquery bound state; 5. TEMP in the server.
