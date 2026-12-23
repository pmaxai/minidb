# Progress
Updated: 2026-12-23 07:56 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/statements-ahead merged at da5b9ba, exp/row_write-cells at 3215b8b, new defaults)
Last run: unfinished: this run is still working (07:56 UTC); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
`./build.sh threads` (probe_server clean), tools/small_limits.sh and
tools/arm64.sh ok; no gcc-12 here.
Benchmarks (07:51 UTC 23 Dec, 2 cores, Intel Xeon @ 2.10GHz, AVX-512 + AMX:
another machine than before, embedding slower), full size, two runs, all
ok: vec1m_r95 0.011-0.015 s (recall 0.972) | r99 0.011 | exact 0.014 |
vec_index_query 0.011 (0.979) | keyword 0.016-0.021 | hybrid 0.015 |
embed_docs_minilm 3.3-3.9 | load_rows 0.53 | join3 0.010 | server lookups
8 clients 1.0-1.2 million/s | server_commit_8 2.5-3.7x one client
(target 3x). README.md has the table.

## Current task
None open.

## Done (latest 10, newest first)
- 08:08 UTC (23 Dec) speed: conditions with subqueries are tested after the
  others (subquery.c subs_last), UPDATE and DELETE keep the results of
  correlated subqueries while they look for rows: 50 -> 5 ms.
- 07:34 UTC (23 Dec) speed: views, WITH tables and subqueries made of
  UNION ALL get the query's conditions, ORDER BY and LIMIT into each part
  (push.c): one row of two tables 7.8 -> 0.02 ms, the newest 7 6 -> 0.03.
  Compounds with several VALUES rows have no affinity, as in SQLite.
- 07:08 UTC (23 Dec) speed: joins whose result does not show the order of
  the rows (counts, sums, groups) loop by the tables' real sizes
  (joinown.c): 38 -> 2.3 ms, 82 -> 13 ms. Conditions on the outermost
  table are tested before its row is copied. SQLite's LIKE estimate.
- 06:18 UTC (23 Dec) joins with stored subqueries loop in SQLite's order
  (joincost.c access_expected: GROUP BY counts as 100 rows, LIMIT n as n):
  53 -> 0 of 162 plans differ, small results come first (1 ms -> 0.01).
  ORDER BY day, id LIMIT k walks an index on day under any WHERE, too.
- 06:05 UTC (23 Dec) speed, all found by tools/probe_slow.py: compounds
  with ORDER BY … LIMIT read each part's first rows (7.8 -> 0.06 ms),
  row values in IN by a hash set (310 -> 3.3 ms), first groups under any
  WHERE by an index walk, IN sets hold each value once (was quadratic).
- 05:54 UTC (23 Dec) speed: join levels bounded by other tables' values
  (`e.at BETWEEN s.a AND s.b`) read a range of rowids or of an index
  (joinrange.c): 1086 -> 0.2 ms. Found by the new tools/probe_slow.py
  (random queries, worst ratios to sqlite3). Fix: a race when the int8
  copy of changed vectors was made on several threads (leaked rows).
- 05:25 UTC (23 Dec) speed: joins by rowid fetch rows ahead (joinahead.c):
  300k orders with 200k customers 95 -> 26 ms. Fixes: a UNION of which one
  row is wanted (LIMIT 1, scalar subquery) gives SQLite's row (the first
  core's first); unknown names in subqueries over a folded `WHERE 0`.
- 04:56 UTC (23 Dec) speed: conditions of a join are tested as soon as
  their tables have a row (joinearly.c); LIKE, IN, OR, functions and
  subqueries were only tested on finished pairs: 75 -> 3 ms, joins without
  an equality 38.8 s -> 16 ms. tools/probe_join_filters.py.
- 04:37 UTC (23 Dec) speed: rows under a distance of another row (vecnear.c:
  near-duplicates, `JOIN b ON dist(a.e, b.e) < c`, EXISTS) come through the
  index or clusters: 5,000 rows with themselves 1301 -> 27 ms.
- 04:12 UTC (23 Dec) fix: use after free when a statement built an index
  again that it was reading (rows deleted and appended since; fuzzer).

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
2026-12-23 07:22 UTC, reflection 42 (same run, 30 commits since the last).
- Deep checks: full checking run 6388/6388, small_limits, threads, arm64
  ok; fuzzer 5 runs of 7-15 min: one use after free (an index built again
  while the statement read it; fixed), then 0 problems in 19,000 scripts;
  thread sanitizer: one race (rows of the int8 copy let go on several
  threads; fixed).
- Gains: writing down queries of applications kept finding searches that
  scored every row (joins, scores, missing vectors, query vectors from
  elsewhere, near-duplicates: all 10-100x now). Then a chance find (a join
  tested `a.id % 500 = 3` on finished pairs: 100 s) led to
  tools/probe_slow.py: random queries by how many times slower than
  sqlite3 they are. It found ten more gaps of 10-2500x within an hour,
  none of them in a benchmark. Should have been written weeks ago.
- Waste: measuring on a noisy machine (alternate runs, medians); docs
  edited with times I had guessed.
- Recurring: a flag that says "this holds" set before every current row
  was tested (Scan.by_early); planning costs that small queries notice
  (join3 2 -> 6 ms, seen only in the benchmark): run it before committing.
- Design: copying SQLite's plan everywhere costs speed where the order of
  rows cannot show; joinown.c now decides by real sizes there. More of
  that is the best next step.
- Next: 1. own order also where a full ORDER BY hides the rows' order;
  2. EXCEPT / INTERSECT with ORDER BY and LIMIT from both sides' first
  rows; 3. first groups under HAVING and running windows; 4. memory of
  correlated subqueries; 5. conditions into UNION ALL views.
