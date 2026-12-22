# Progress
Updated: 2026-12-22 11:47 UTC

## Session
Focus: build | since: 2026-12-22 11:35 UTC (the exploration from 07:05 measured all its approaches: vector_index D-I, five embed() variants; ended 3.5 h early) | next: explore from 2026-12-23 11:35 UTC
Experiment in progress: none
Last run: finished (2026-12-22 11:47 UTC: exploration ended, compound view types done; gate ok)

## Status
All public tests pass: stages 1-16, full run 6388/6388, also with the
checking build (stage14: tests/edge.py portable, threads, memory ok, also
--gb 4; baseline/arm64 skipped, no qemu; tools/arm64.sh 1820/1820).
Benchmarks: README.md has the table of the latest full run.

## Current task
None open. Next 4's items (CREATE TRIGGER, WITHOUT ROWID, RIGHT/FULL
JOIN not last) appear in no public test: weigh them against speed steps
(EXPERIMENTS Ideas) and new differential probes before starting one.

## Done (latest 10, newest first)
- 2026-12-22 11:45 UTC: a view over a compound gets SQLite's column types
  (first core's affinity, BLOB when another core can give text to a
  numeric column or numbers to a text one; declared type or INT/REAL/
  TEXT/NUM/BLOB). unittests/sql/view_compound_types.sql (13 of 14 equal
  to SQLite; a column through a FROM subquery still loses its declared
  type).
- 2026-12-22 11:35 UTC: exploration ended. Measured and dropped: ivf_pq,
  one search on two cores, pipelined row fetch, a second pivot per list,
  batched list ordering; embed(): short attention in f32, weight prefetch,
  tensor-parallel short texts, VNNI for few rows (EXPERIMENTS.md).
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

## Next (at most 10)
0. Next exploration: embed() of a short text (0.55 ms; 2x off its weight
   bandwidth bound): a tensor-parallel split (heads per thread, output and
   second feed-forward products split by inputs, one sum of partials);
   EXPERIMENTS "embed: where a short query's time goes". Vector search:
   4-bit list means for the r95 centroid pass (~8%).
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
   FULL JOIN not as the last join, TEMP tables in the server; GROUP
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
2026-12-22 11:25 UTC, reflection 39 (end of the vector_index exploration).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (11045 runs, 0
  problems); gate after every merge; answers compared on 1M exact and
  filtered queries for every exact-path change.
- Gains: ivf_rank default (r95 -30%), filters on column copies in the
  exact walk (f10/f1 -50%), 8-bit centroids, only ~45 of 2000 lists
  ordered by an exact search (1M exact 0.025 -> 0.019 s).
- Waste: ivf_pq took an hour to show its estimate needs twice the bytes;
  two cores per search, pipelined row fetch and a second pivot each
  died on a fact a 5-minute measurement shows (wake-up cost, the int8
  bound pass dominating, distance concentration): measure the premise
  first. Notes carried clock times guessed ahead of `date -u`.
- Recurring: wall-clock A/B between processes is noise (+-25%); only
  in-process alternation (rdtsc per variant) decides 5-10% changes.
- Design: vector search now reads the query's whole data cluster (big
  lists, 1500-2800 rows; nearest rows spread through it) with no rigorous
  bound left to split it; the approximate side is near its 1/3-bit
  limits. The short-text embed() (0.55 ms, 4x a vector search) is 2x off
  its weight-bandwidth bound: that is where search by meaning has most
  to gain.
- Next: 1. build session from 15:05 UTC (Next 4: triggers, WITHOUT
  ROWID, RIGHT/FULL not last, TEMP in the server); 2. next exploration:
  embed() of short texts split as tensor-parallel inference (heads per
  thread, partial sums), EXPERIMENTS "embed: where a short query's time
  goes"; 3. 4-bit list means for the r95 centroid pass.
