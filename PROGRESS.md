# Progress
Updated: 2026-12-22 03:43 UTC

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
- 2026-12-21 23:55 UTC: clones share their table's column indexes
  (refcounted positions; a rebuild makes a new node when threads run):
  server lookup after an INSERT on 300k rows 2.1 ms -> 63 us. TSan clean.
- 2026-12-21 23:05 UTC: column indexes stay in use through appended rows
  (1M rows: lookup after an INSERT 4.6 ms -> 40 us). probe_index_tail.py.
- 2026-12-21 23:00 UTC: keyword index of a table read into memory made from
  the stored one; pair postings sorted at once: 0.45 -> 0.21 s (200k docs).
- 2026-12-21 22:40 UTC: column-copy filter answers kept per table version:
  vector search with a 0.1% filter 16 -> 7 ms (50 queries, 1M rows).
  substr() at the ends of 64 bits as SQLite (funcdiff).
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
   pragmas (table_info and pragma_table_info() since 03:14 UTC; not
   table_xinfo, index_list); GROUP BY DESC-reversal quirk with a key
   collation differing from the column's; UNION/INTERSECT/EXCEPT dedup
   ignores a column's collation (SQLite: NOCASE merges 'A' and 'a'), and
   x IN (compound with such a column) then differs too. Row values since
   04:00 UTC (tools/probe_rowvalue.py).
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
2026-12-22 02:55 UTC, reflection 35 (SQL paths after the first row; writes).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (10815 runs, 1
  problem: nested replace() 25 s on its way to the size limit: fixed,
  0.25 s); differential probes after each change; 30 query shapes on
  300k rows against sqlite3 (minidb faster in 22).
- Gains: a probe made to reach the hash-set path (8+ values, second row)
  found x IN (SELECT y) comparing texts in BINARY whatever the collation
  (~150 of 2069 collatediff statements in the old build). Speed: IN
  (SELECT) as lookups 66 ms -> 36 us, correlated EXISTS 600 -> 47 ms,
  small inner tables looked up, LIKE 'abc%' 17 -> 12 ms, hybrid 1.5x.
- Waste: UTC times guessed twice more: now always T=$(date -u +%H:%M) in
  the command that writes; a measuring script deadlocked on a pipe.
- Recurring: fast paths that start after the first row or second want
  (IN sets, automatic indexes, column copies, gaps closed) are where the
  probes did not reach: each probe must be checked to cross the switch.
- Design: fits. Weak spots: window PARTITION BY sorts with the generic
  comparator (2x SQLite); after a DELETE every cache compares all Row
  pointers once; real -> text digits (SQLite 3.53 makes 18-19 digits with
  its own arithmetic: EXPERIMENTS Ideas).
- Next: 1. exploration 07:30 UTC: r95 10x exact (now 2x); 2. window
  sort keys; 3. real -> text; 4. hub sessions storing index data.
