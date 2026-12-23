# Progress
Updated: 2026-12-23 03:18 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/statements-ahead merged at da5b9ba, new default)
Last run: unfinished: this run is still working (03:18 UTC); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
`./build.sh threads` (probe_server clean), tools/small_limits.sh and
tools/arm64.sh ok; no gcc-12 here.
Benchmarks (18:21 UTC, 2 cores, Intel Xeon @ 2.30GHz, AVX-512 + AMX), full
size, all ok: vec1m_r95 0.009 s (recall 0.972) | r99 0.012 | exact 0.018 |
vec_index_query 0.012 (0.979) | keyword 0.021 | hybrid 0.023 |
embed_docs_minilm 2.5-2.6 | load_rows 0.53 | single_inserts 1.04 | server
lookups 8 clients 1.3 million/s | server_commit_8 2.5-3.5x one client
(target 3x). README.md has the table.

## Current task
None open.

## Done (latest 10, newest first)
- 03:18 UTC (23 Dec) speed: aggregates over moving window frames take rows
  out again (min/max: a queue) and RANGE bounds are found by halving; both
  were quadratic: 20,000 rows 490-1990 -> 5 ms. tools/probe_window_frames.py.
- 03:14 UTC (23 Dec) speed: a table with some missing vectors (NULL, zero)
  is searched through its index, clusters and int8 copy like any other
  (before: every distance computed): 30k x 64 1.3-2.5 -> 0.06 ms. Exact
  searches in clusters give up only after their first lists. Scores,
  windows and groups search exactly whatever the recall target.
- 02:57 UTC (23 Dec) rows equal in ORDER BY (or without one) of one small
  table come in the order of the index SQLite reads, also for windows:
  79.3 -> 99.98% of random queries. tools/probe_index_ties.py.
- 02:57 UTC (23 Dec) speed: window functions read only the first rows they
  need (wintop.c), stored subqueries only what the query can use (push.c):
  numbered searches 14-17 -> 0.3 ms, newest order per customer (1M rows)
  1000 -> 30 ms, one group of a view 20 -> 0.1 ms. tools/probe_push.py.
- 02:21 UTC (23 Dec) speed: scores made of a distance or rank (1 - d DESC,
  1 / (1 + d), round(), -rank; score.c) search like it, also in WHERE,
  joins and groups (max(1 - d)): 30k x 64 3.3 -> 0.5 ms.
- 02:12 UTC (23 Dec) reviewed exp/statements-ahead (long INSERTs parsed by a
  second thread while the one before runs): new default, load_rows 0.60 ->
  0.50 s, in memory 0.33 -> 0.20 s.
- 01:44 UTC (23 Dec) speed: searches over joins on tables still in the file
  read the nearest rows first, then what they join: 90 -> 16 ms.
- 01:34 UTC (23 Dec) speed: searches over joins (chunks JOIN docs ORDER BY
  distance LIMIT 10; fts5 JOIN docs ORDER BY rank) and by groups
  (min(distance)) find the best rows first: 5.8 and 54 -> 0.3 ms.
- 01:34 UTC (23 Dec) aggregates of an enclosing query inside a subquery
  (aggouter.c) and inner joins whose ON names a later table gave wrong
  answers; ON of a LEFT JOIN naming one is an error now, as in SQLite.
  Costs of walking an index as SQLite's (joincost.c walk_rows).
- 01:06 UTC (23 Dec) speed: lookups through an index stored in the file:
  5000 on a 1M-row file 0.17 -> 0.12 s.
- 01:00 UTC (23 Dec) speed: joins that only count their last table take an
  index lookup's rows at once (joincount.c): 147 -> 13 ms.
- 00:52 UTC (23 Dec) speed: correlated subqueries run once per different
  outer values (memo.c): 1M rows 720 -> 99 ms, 3.0 -> 0.14 s; joins in
  them no longer run out of memory unless every key differs.
- 00:30 UTC (23 Dec) speed: `WHERE distance < c` in vector searches: nearest
  5 under a threshold 4.4 -> 0.26 ms, count under it 3.1 -> 0.63 ms.
- 00:26 UTC (23 Dec) views, WITH tables and FROM subqueries are folded into
  their query (fold.c): a lookup in a view of 1M rows 160 -> 0.01 ms, a
  vector search over a subquery 6.4 -> 0.4 ms. Subqueries have no rowid.
- 00:09 UTC (23 Dec) speed: ORDER BY an indexed column with LIMIT over a
  join walks the index (1M rows: 220 -> 0.1 ms). tools/probe_join_topk.py.
- 00:05 UTC (23 Dec) joins loop as SQLite plans them (joincost.c), tables
  without an index in its automatic index's order: rows, ties and
  group_concat as from SQLite; LEFT + INNER joins 3-10x faster.
- Older entries: docs/history.md ("Done entries moved ...").

## Next (at most 10)
1. Search speed: "the encoder sideways" (embed of long texts), 4-bit list
   means for the r95 centroid pass (EXPERIMENTS Ideas): for the explorer.
2. Column indexes after writes (1M rows, lookup 25 us): kept through
   appends, UPDATEs of other columns and clones (transactions, every server
   write: 300k rows, lookup after an INSERT 2.1 ms -> 63 us) and DELETEs
   (3.1 ms on 1M rows: one pass making the arrays again; a DELETE of one
   row costs 0.4 ms itself: closing the gap in Table.rows, Ideas "storage"). After a DELETE the caches still compare all
   Row pointers once (memcmp; a journal of deleted positions would skip it).
   Also: ivf_file_load taking codes and statistics from the file; NEON for
   ivf_bits.c and ivf_bytes.c.
3. Hub sessions store no indexes yet (index data is written inside their
   commits).
4. SQL not done (found by trying everyday statements, 04:45 UTC):
   CREATE TRIGGER, WITHOUT ROWID tables (rows in key order), TEMP tables
   in the server, a stored rank function of fts5 tables; GROUP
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
2026-12-23 01:34 UTC, reflection 41 (same run, 18 commits since the last).
- Deep checks at dccfc64: full checking run 6388/6388, small_limits,
  threads and arm64 ok, thread sanitizer 0 reports, fuzzer 4 runs of 10-12
  min (about 35,000 scripts, 0 problems).
- Gains: modelling SQLite's planner (joincost.c) instead of tuning a score
  made the order of rows equal in 99-100% of the probe's queries, and the
  plans it picks are the faster ones, too. Folding subqueries (fold.c) and
  keeping correlated results (memo.c) were 10-1000x on statements people
  write every day, on 1M rows; no benchmark has them.
  The largest gap was in search itself: a distance or a rank ordered
  over a join (how searches are usually written) scored every row; found
  by writing down queries of an application, not of a benchmark.
- Waste: three wrong answers of my own (a carried-over condition, an ON
  tested after a LEFT JOIN's row of NULLs, unknown names in subqueries
  that never run); each found by the next larger probe, none by the 6388
  tests. Conditions that hold for NULLs (IS, IS NULL, OR) were missing in
  the join probes and are in them now.
- Recurring: subqueries bind late, so everything that has to know what a
  query reads (indexes that cover it, ONs, memo, aggregates of an
  enclosing query) must call bind_unrun first.
- Design: fits. Next to grow: memory of correlated subqueries (Ideas).
- Next: 1. release a subquery's memory after each run; 2. first groups
  with running windows (GROUP BY day … OVER (ORDER BY day) LIMIT 10: 62
  against 5 ms); 3. EXCEPT / INTERSECT by hash without sorting (128
  against 39 ms); 4. `x IS y` as a lookup in joins; 5. WITHOUT ROWID.
