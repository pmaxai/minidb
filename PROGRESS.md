# Progress
Updated: 2026-12-23 16:19 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/statements-batched at f8ac4c2 merged 13:00 UTC 23 Dec, new default)
Last run: unfinished: this run is still working (14:40 UTC); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
`./build.sh threads` (probe_server clean), tools/small_limits.sh and
tools/arm64.sh ok; no gcc-12 here.
Benchmarks (10:52 UTC 23 Dec, 2 cores, Intel Xeon @ 2.10GHz, AVX-512 + AMX),
full size, all ok (range of three runs since 07:41): vec1m_r95 0.008-0.015 s
(recall 0.972) | r99 0.008-0.011 | exact 0.010-0.014 | vec_index_query
0.007-0.012 (0.979) | keyword 0.016-0.021 | hybrid 0.015-0.017 |
embed_docs_minilm 3.1-3.9 | load_rows 0.53-0.55 | join3 0.007-0.010 | server
lookups 8 clients 1.0-1.6 million/s | server_commit_8 2.5-3.7x one client
(target 3x: 3.3x in the last run, not met in every run). README.md has the
table.

## Current task
None open. Left of "lookups that scan" (small): (a, b) > (x, y) beyond its
first column, GROUP BY and DISTINCT of an expression or NOCASE column with a
LIMIT by its index, row order of small tables as SQLite's with indexes on
expressions or partial ones (joincost.c does not know them:
probe_index_values.py --order 86%).

## Done (latest 10, newest first)
- 16:19 UTC (23 Dec) speed: joins with GROUP BY group the large table's rows
  before they join them (joingroups.c; group.c's loop is groupscan.c now):
  400k rows with 20k, a count per key 70 -> 18 ms (sqlite3 188), a sum per
  column of the joined table 61 -> 10. A joined table's columns count as one
  value per group when its key is equal to a GROUP BY term, so more joins
  take the order of their sizes. tools/probe_join_groups.py (22,000
  queries 0 differ).
- 15:48 UTC (23 Dec) speed: a correlated subquery on a large table still in the
  file reads its few rows anew for each run and lets them go (cold_release),
  instead of reading the table at its 65th run: a count, the last or no
  comment per task 40 -> 3-4 ms in a process of its own. Fixes: FILTER made
  aggregates of a NOCASE column compare its texts as BINARY (count(DISTINCT),
  max, group_concat(DISTINCT)); tools/probe_cold.py compared half its queries
  with a run that had not read the tables either.
- 15:11 UTC (23 Dec) speed: in a large table still in the file, the ends of an
  index's run are found by reading a few rows where its 8-byte prefixes are
  alike (cold_edge.c), and ORDER BY … LIMIT, min() and max() along an index
  read their rows only: 300k rows, one statement per process: a web address
  21.9 -> 2.0 ms, a day of a year's times 32.5 -> 2.7, the last three
  42.9 -> 1.8. tools/probe_cold_ends.py (12,100 processes 0 differ).
- 14:40 UTC (23 Dec) speed: indexes on expressions, NOCASE / RTRIM and partial
  ones are stored in the file as well, and what reads a large table in part
  uses the first two items of every index (cold_index.c): one statement per
  process on 300k rows by a partial index 22.5 -> 2.0 ms. Fix, wrong data
  stored: a new process did not check unique indexes on expressions or
  partial ones when it wrote to a large table it had not read
  (probe_cold_write.py and probe_index_alter.py find it now).
- 14:18 UTC (23 Dec) speed: a table read whole from the file takes its column
  indexes from there, too (colidx_load.c), and all of them are stored, with
  the prefixes of two columns ("CIX2"; older files are read): queries in a
  process of their own that need two whole tables of 200-300k rows and an
  index 150-515 -> 50-97 ms.
- 14:02 UTC (23 Dec) speed: `x IN (SELECT col FROM t)` and EXISTS look values up in
  t's index while they are few beside its rows (a set of all of them only
  after that; EXISTS with more conditions runs per row for as long as that
  costs less): 100 rows against 300k 25-45 -> 0.2-0.4 ms.
- 13:36 UTC (23 Dec) speed: an OR whose sides all have an index (ixor.c), lists
  of row values, x = 1 OR x = 2, LIKE 'abc%' over a NOCASE index and GLOB
  'abc*' read only those rows: 200k rows 8-23 -> 0.02-0.1 ms.
- 12:55 UTC (23 Dec) speed: indexes on expressions, with NOCASE / RTRIM and partial
  ones find rows (xvals.c: the items' values in a table parallel to the
  rows; also ORDER BY, min/max, correlated subqueries, join levels). 200k
  rows, a round trip: `lower(email) = …` 17 -> 0.02 ms, a NOCASE UNIQUE name
  7.4 -> 0.02, `json_extract(doc, …) = …` 50 -> 0.1 (40 rows), a join by a
  NOCASE name 6.3 -> 0.03. Fix: BETWEEN compares each side with its own
  collation. tools/probe_index_values.py (300,000 statements, 1 differs:
  SQLite's own LIMIT quirk).
- 12:15 UTC (23 Dec) speed: join levels are found by several columns of an index
  and bounds on the next (joinkeys.c): 5000 rows joined by (tenant, email)
  over 200k rows 3470 -> 10 ms (sqlite3 6.5), count per row of a range
  behind an equality 710 -> 2.3 ms.
- 11:47 (23 Dec) speed: every index is a candidate with all its columns
  (ixpick.c, colidx_find.c), not only the first index on a column with that
  column alone: `tenant = 5 AND email = …` over an index on both 0.9-20 ->
  0.03 ms on 200k rows (a full round trip), `tenant = 5 ORDER BY ts DESC
  LIMIT 3` 0.6 -> 0.03, correlated max() 2.6 -> 0.04. Found by
  timing everyday queries on a multi-tenant table (tools/probe_index_pick.py).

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
   mixed collations (probe_compound --coll 2 of 6400). The unique keys of
   indexes on expressions / partial ones (xindex.c) are kept through
   appends and in-place UPDATEs, made again after a DELETE.
   generate_series (not in SQLite's library, but agents try it).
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
2026-12-23 10:57 UTC, reflection 43 (same run, 9 commits since the last).
- Deep checks at ee60b3e: full checking run 6388/6388, fuzzer 15 min
  (14,144 scripts, 0 problems), small_limits ok, all probes: only known
  quirks and what SQLite 3.55 changed. arm64 and threads last at 05-07 UTC.
- Gains: random statements that CHANGE data, compared with sqlite3
  (probe_self_change, probe_upsert, probe_alter, probe_index_tail): more
  than ten bugs in a few hours, some of them wrong data that was stored,
  while all 6388 tests passed. Until now nearly all probes only read.
  Speed: indexes that follow changes (100x on change + lookup), bulk
  upserts (7x), recursion (10x), unique keys in slot tables (3x).
- Waste: ~40 min following SQLite 3.55 (the container's Python was
  updated) before checking which version the tests are from. Ask both
  Pythons and tests/ first (docs/DEVELOPMENT.md "Which SQLite").
- Recurring: a pointer to an old row kept over a change of that row (3 of
  the bugs): take the copy, or swap the pointer, before the row is freed.
  Work per row over arrays of the whole table (flags, keys, positions).
- Design: fits. What is written as "expression = value" is the last common
  lookup without an index (lower(email), json_extract(...)).
- Next: 1. indexes on expressions and partial indexes as access paths;
  2. closing the gap in Table.rows; 3. EXCEPT / INTERSECT with ORDER BY
  and LIMIT; 4. first groups under HAVING; 5. memory of correlated
  subqueries.
