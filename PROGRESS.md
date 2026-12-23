# Progress
Updated: 2026-12-23 23:55 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/vector_index-tree at 298ae46, -place at 6280b3f merged 20:51 UTC 23 Dec)
Last run: unfinished: this run is still working (20:32 UTC); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
`./build.sh threads` (probe_server clean), tools/small_limits.sh and
tools/arm64.sh ok; no gcc-12 here.
Benchmarks (16:55 UTC 23 Dec, 2 cores, Intel Xeon @ 2.10GHz, AVX-512 + AMX),
full size, all ok: vec1m_r95 0.006 s (recall 0.972) | r99 0.006 (0.998) |
exact 0.008 | vec_index_query 0.008 (0.979) | keyword 0.020 | hybrid 0.015 |
embed_docs_minilm 2.8 | load_rows 0.51 | join3 0.007 | group_by 0.078 |
server lookups 8 clients 1.1 million/s | server_commit_8 3.2x one client
(target 3x, not met in every run). README.md has the table.

## Current task
None open. Small things left of "lookups that scan": GROUP BY and DISTINCT of an expression or NOCASE column
with a LIMIT by its index, joincost.c does not know indexes on expressions.

## Done (latest 10, newest first)
- 23:55 UTC (23 Dec) fixes, found with stand-ins for the program that any probe
  can use (tools/cold_shell.py: a process per query; param_shell.py: literals
  as parameters of prepared statements; serve_shell.py: through a server): a
  join of a large table in the file with a derived table by a REAL key was
  empty (since 23 Dec 17:42); preparing a compound query with LIMIT ? or
  read_vectors(?, ?) failed; LIMIT (SELECT …) of a compound was refused;
  searches at recall 0.95 found none of the nearest rows where numbers of 1e6
  stand next to differences of 1 (floats cannot tell the lists apart: exact
  search then).
- 22:38 UTC (23 Dec) fixes: since 20:32 a query in a process of its own along an
  index with a long IN list or a function of constants could crash or give
  wrong rows (sets kept in an arena that was reset: `eval_borrow`, eval.h;
  tools/probe_cold_kept.py); an l2 index over vectors whose squares overflow
  a float crashed (tools/probe_vec_huge.py); swapped pages in a damaged file
  are an error now (btree.c checks the rowids' order; fuzz_file.py aims at
  the pages' fields). tools/macos.sh and tools/warnings.sh: compile checks
  for macOS and for what another gcc could warn about.
- 20:51 UTC (23 Dec) proposals merged, both as defaults: exp/vector_index-tree
  (groups of lists: searches at 1M vectors x1.2-2.4 with the same answers) and
  exp/vector_index-place (without AMX tiles: hybrid 0.096 -> 0.014 s).
- 20:32 UTC (23 Dec) speed: queries in a process of their own: a LIMIT along an
  index or the rowids stops when enough rows pass; groups, counts and sets
  come from an index's stored data alone if it has the columns (cold_cover.c):
  25-88 -> 2-22 ms. IN and EXISTS sets of close integers are bits (inset.c);
  pages written with OR use the index's range (1.7 -> 0.05 ms in memory).
  tools/probe_cold_cover.py (in the gate).
- 19:42 UTC (23 Dec) speed: transactions on large tables: a new version of the
  rows' array is made in the one the last version let go (rows.c): BEGIN,
  UPDATE of one of 1M rows, COMMIT 0.8 (every 64th: 23) -> 0.04 ms. Server:
  while one session reads a large table into memory, searches of the others
  go on from the file (1M vectors: a stall of 3 s -> none); with a client
  writing all the time, filtered searches 540-645 -> 2200-2600/s. A stored
  vector index is loaded without the int8 copy (first search 1.5 -> 0.9 s).
  PRAGMA table_list, database_list, quick_check, encoding, foreign_keys.
- 18:52 UTC (23 Dec) speed: searches and filters after single changes: what is
  made from rows follows the last 256 rowids changed (rownotes.c) instead of
  comparing all rows, and nothing moves the codes of a million rows for one
  DELETE: 1M vectors without an index 6-55 -> 0.4 ms after a change, with one
  1.1 -> 0.3, filtered 1.7-2.2 -> 0.3-0.6. tools/probe_changes.py (in the gate).
- 18:33 UTC (23 Dec) fix: filters gave wrong rows after about 20 single DELETEs in
  a large table whose column has NULLs or reals (a block's count came back
  to 0; since 22 Dec 06:34).
- 17:42 UTC (23 Dec) speed: joins on tables in the file use conditions on each
  table and the few rows they leave of the small ones (cold_join.c): one per
  process 50-87 -> 3-17 ms; `LIKE '%text%'` over 200k rows 14-17 -> 3-6 ms
  (scan_cc.c). PRAGMA integrity_check finds NULLs in NOT NULL columns and
  equal entries of unique indexes, too (integrity.c). UPDATE OR IGNORE and
  RETURNING take the rows in the index's order also at its first use.
- 17:12 UTC (23 Dec) speed: a correlated subquery that aggregates the rows of one
  key is computed for all keys at once when its runs have cost as much
  (subgroups.c): a count per task, 200k tasks, 374 -> 141 ms. Fix: since
  16:53 a process that read a changed table with its stored index could
  crash (colidx_load.c, no sort key). The gate runs short probes with new
  random numbers now (tools/gate_probes.sh), which find such things.
- 16:48 UTC (23 Dec) speed: a radix sort by lists of values (keysort.c) for column
  indexes, ORDER BY, GROUP BY and windows; an aggregate's state is 64 bytes
  (was 152); a large LIMIT cuts a buffer down instead of keeping a heap:
  indexes on 600k rows 86-442 -> 32-130 ms, ORDER BY of 300k rows with a
  LIMIT 265-633 -> 27-113, 200k groups 118 -> 45, a window's sort 460 -> 176.
- 16:19 UTC (23 Dec) speed: joins with GROUP BY group the large table's rows
  before they join them (joingroups.c; group.c's loop is groupscan.c now):
  400k rows with 20k, a count per key 70 -> 18 ms (sqlite3 188), a sum per
  column of the joined table 61 -> 10. A joined table's columns count as one
  value per group when its key is equal to a GROUP BY term, so more joins
  take the order of their sizes. tools/probe_join_groups.py (22,000
  queries 0 differ).

## Next (at most 10)
1. Search speed: "the encoder sideways" (embed of long texts), the estimate's
   sample relative to its lists' means (EXPERIMENTS Ideas): for the explorer.
2. A DELETE in the middle of 1M rows costs 0.2 ms for Table.rows, and a
   filtered search after it 0.3 ms for the column's copy (Ideas "storage").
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
2026-12-23 16:57 UTC, reflection 44 (same run, 13 commits since the last).
- Deep checks: full checking run 6388/6388, fuzzer 15 min (11,133 scripts,
  0 problems), threads, arm64 and small_limits (now with six more probes) ok.
- Gains: timing everyday queries of an application (112 of them on a
  multi-tenant schema, 1.3M rows) against sqlite3, warm and one per
  process: gaps of 10-1000x that no benchmark or test showed (indexes by
  several columns, NOCASE, expressions, partial ones, OR, joins by two
  columns, long texts in stored indexes, sorts). Now 1.0 s against 1.8 for
  all of them when warm; one per process about 1.5 against 0.95 (80 of
  them; whole tables are read).
- Found on the way: unique indexes on expressions were not checked in a new
  process (duplicates stored), FILTER lost collations, a probe whose two
  sides did the same thing. Probes that run a process per statement find
  what those with one long session cannot.
- Waste: optimizing by guess what a sample could tell (grouping before a
  join made selective queries 20x slower until it asked for the share).
- Recurring: a shortcut for one caller, written again for the next (range
  walks, sorts): keysort.c, ix_picks and cold_entries replaced 3-5 each.
- Next: 1. subqueries per row as one grouped pass (counts per parent);
  2. joins and GROUP BY one per process without reading whole tables;
  3. groups along an index; 4. closing the gap in Table.rows (DELETE).
