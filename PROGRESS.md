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
- 10:14 UTC (23 Dec) the Python of this container has SQLite 3.55 now, newer
  than the tests' (3.52-3.54): what differs is listed in
  docs/DEVELOPMENT.md; excluded.* shows the values as given again after a
  rowid conflict (09:45 followed 3.55), except with a CHECK or a generated
  column, as SQLite 3.45 to 3.54.
- 09:54 UTC (23 Dec) `sqlite_schema` / `sqlite_master` (tools and agents ask for
  them first). Fixes found by the new tools/probe_alter.py (198,000
  statements 0 differ): DROP COLUMN left the column's CHECK behind (files
  know now where a CHECK was written), renames to keywords broke index
  expressions, a rename changed functions of that name, the rowid in
  generated columns, STORED columns added to empty tables, DEFAULT of an
  INTEGER PRIMARY KEY, generated columns after OR REPLACE put in a DEFAULT.
- 09:41 UTC (23 Dec) speed: upserts of several rows are worked out together,
  then stored as one INSERT and one UPDATE (upsert_bulk.c): 20,000 rows that
  all conflict 177 -> 24 ms with a CHECK and a generated column, 2 rows into
  1M 0.83 -> 0.035 ms. Fixes found by the new tools/probe_upsert.py (144,000
  statements 0 differ): generated columns that read an automatic id were
  NULL (!), a rowid that is no integer fails before any conflict, changes()
  is 0 after every failure, `rowid` alone in DO UPDATE.
- 09:24 UTC (23 Dec) speed: unique keys in slot tables of row pointers and
  hashes instead of maps of key bytes (keyidx.c, newkeys.c): 1M rows with a
  UNIQUE text 1.9 -> 0.57 s (sqlite3 0.8), the first INSERT after it 300 ->
  55 ms, ROLLBACK TO 205 -> 3 ms (the lookups go back to the old table). An
  index is built for the second lookup also when rows changed in between.
- 09:09 UTC (23 Dec) speed: WITH RECURSIVE runs no query per row (cte.c):
  series and splitting evaluate their expressions directly (1M rows 0.96 ->
  0.10 s, sqlite3 0.13), joins with trees and graphs run for up to 4096
  queued rows at once (19,500 rows 58 -> 3.3 ms, sqlite3 8). Limit 10M rows
  or 1 GB instead of 1M rows. probe_recursive knows graph walks.
- 08:59 UTC (23 Dec) fix + speed: an upsert of 2000 rows into a table of
  100,000 ran out of memory (arrays of a flag per table row for each row):
  flags are kept and only those set are unset (rowflags.c). 1000 rows into
  100,000: 103 -> 3.6 ms, DO NOTHING 27 -> 0.8 ms.
- 08:41 UTC (23 Dec) fixes found by the new tools/probe_self_change.py
  (statements that change the table they read): last_insert_rowid() after an
  INSERT that failed on a later row, ON CONFLICT clauses checked without
  rows, RETURNING of new rows that a later one replaced.
- 08:33 UTC (23 Dec) speed: column indexes follow every kind of change
  (colidx_follow.c): INSERT, UPDATE of indexed columns, DELETE, REPLACE and
  upsert note their rows; lookups read the arrays with the notes or merge
  them in one pass. 300k rows, one change and one lookup: ORDER BY day DESC
  LIMIT 5 100 -> 0.08 ms, a range 15 -> 0.1 ms, equality 0.8 -> 0.1 ms.
  Fix: REPLACE INTO t SELECT … FROM t stored texts of freed rows (wrong
  data!), found by tools/probe_index_tail.py, which knows all changes now.
- 08:08 UTC (23 Dec) speed: conditions with subqueries are tested after the
  others (subquery.c subs_last), UPDATE and DELETE keep the results of
  correlated subqueries while they look for rows: 50 -> 5 ms.

## Next (at most 10)
1. Search speed: "the encoder sideways" (embed of long texts), 4-bit list
   means for the r95 centroid pass (EXPERIMENTS Ideas): for the explorer.
2. A DELETE of one row in 1M costs 0.4 ms itself: closing the gap in
   Table.rows (Ideas "storage"), and the caches then compare all Row
   pointers once (memcmp; a journal of deleted positions would skip it).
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
   An UPDATE of an AUTOINCREMENT id counts for the next one (SQLite's
   sequence knows INSERTs only).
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
