# Progress
Updated: 2026-12-22 04:41 UTC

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
- 2026-12-22 03:43 UTC: row values as SQLite ((a, b) and multi-column
  subqueries in comparisons, BETWEEN, CASE, IN, UPDATE/DO UPDATE SET
  (a, b) = ...); x IN (VALUES / compound) with SQLite's affinities (old
  build: 1715 of 3600 probe queries differed, now 1). probe_rowvalue.py.
- 2026-12-22 03:22 UTC: json_patch(), json_pretty(); json_tree's top row
  key and path as SQLite derives them from the path text.
- 2026-12-22 03:14 UTC: PRAGMA table_info / pragma_table_info().
- 2026-12-22 02:57 UTC: windows on 1-2 integer keys sort fixed records
  (22 -> 10 ms); substr() of ASCII texts by byte offsets (20 -> 17 ms).
- 2026-12-22 02:14 UTC: EXISTS correlated through one equality: the inner
  values of rows passing the rest of WHERE become a hash set once (1M
  rows 600 -> 47 ms; SQLite 50 ms). tools/probe_exists.py.
- 2026-12-22 02:08 UTC: stage13 fix: x IN (SELECT y) uses x = y's
  collation (y's explicit or column one too) also in its hash set (it
  compared texts in BINARY from the second row on); COLLATE keeps its
  operand's affinity. probe_in_set.py: NOCASE/RTRIM columns, COLLATE.
- 2026-12-22 01:50 UTC: `col IN (SELECT ...)` on an indexed column or the
  rowid becomes lookups (subquery run once unless correlated): 1M rows
  66 ms -> 36 us; probe_in_set.py --index.
- 2026-12-22 01:20 UTC: hybrid search: the LEFT JOIN semi-join list finds
  few keys in a column of ascending integers by binary search (checked
  once per version): hybrid bench 0.043-0.062 -> 0.034-0.036 s.
- 2026-12-22 00:45 UTC: caches after writes: appends keep the column
  copies, int8 copies and ivf entries without a pass over the other rows
  (table_grown_since); column copies close DELETE gaps. 200k x 384: INSERT
  then search 0.57 -> 0.37 ms (filtered 1.43 -> 0.58), DELETE then
  filtered search 2.86 -> 0.96 ms (2 cores, Xeon 2.1 GHz).
- 2026-12-22 00:20 UTC: column indexes kept through DELETE (rows noted as
  pending, taken out at the next lookup): 1M rows, lookup after a DELETE
  14.8 -> 3.1 ms. probe_index_tail.py now also deletes ranges and matches.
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
4. SQL not done: TEMP tables, SQLite's other
   pragmas (table_info, index_list/index_info/index_xinfo and pragma_*()
   done; not table_xinfo, nor DESC of plain index columns); GROUP BY DESC-reversal quirk with a key
   collation differing from the column's; compounds with a COLLATE term
   in ORDER BY, or 4+ cores of mixed collations (SQLite's merge dedups and
   orders its own way: probe_compound --coll 2 of 6400). Row values and
   compound collations since 04:00-04:30 UTC. Indexes on expressions /
   partial ones (04:25 UTC) are no access path; a unique one's keys are kept
   on the table through appends and in-place UPDATEs, made again after
   a DELETE.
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
2026-12-22 03:56 UTC, reflection 36 (SQL breadth: rows, JSON, pragmas).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (12579 runs, 0
  problems; unittests/sql/row_values.sql is in its corpus); sql_regress
  103/103; differential probes after each change.
- Gains: row values (none before: 'row value misused' for every (a, b));
  a probe of x IN (VALUES / compound) found the old build differing from
  sqlite in 1715 of 3600 queries (affinities of VALUES and compound
  columns are their last row's / core's, and SQLite converts both sides),
  now 1. json_patch/json_pretty, json_tree top row, table_info; window
  integer keys 22 -> 10 ms.
- Waste: little; a commit message gave the VALUES numbers wrongly (here
  correct). Python sqlite3 executes one statement per call (scripts).
- Recurring: SQLite's 'affinity of a subquery column' rules (scalar,
  compound, VALUES, IN) keep surfacing: Select.res now keeps every result
  expression of the last run, so new paths should use it.
- Design: fits. Row comparisons are evaluated per row (no index range for
  (a, b) > (x, y) yet: keyset pages scan); compound UNION dedup ignores
  column collations (Next 4).
- Next: 1. exploration 07:30 UTC: r95 10x exact (now 2x); 2. keyset pages
  through an index on the first column; 3. compound collations; 4. window
  text keys; 5. real -> text.
