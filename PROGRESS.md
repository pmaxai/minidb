# Progress
Updated: 2026-12-22 18:26 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none ready (exp/statements-parallel is in progress: src/exec.c, vindex.c and threads.c change there)
Last run: finished (2026-12-22 18:26 UTC, gate ok)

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
- 18:08 UTC speed: single-row changes cost no pass over the table any more
  (1M rows: UPDATE by id 16 -> 0.03 ms, OR REPLACE 80 -> 0.1, upsert 17 ->
  0.02; on a file 14-85 -> 0.1 ms): keyidx.c. tools/probe_keyidx.py.
- 16:52 UTC ON CONFLICT actions of constraints are applied (were ignored);
  upserts test NOT NULL / CHECK first; OR FAIL in upserts and changes().
- 16:41 UTC snippet(), INSERT INTO t(t) commands of fts5, NEAR groups that
  do not match count nothing (SQLite 3.55); tools/fts_textdiff.py.
- 16:23 UTC tools/probe_nested.py (random queries of everything): ON reads
  outer queries; collations and affinities through subqueries and views.
- 16:12 UTC views: view.column, renames rewritten in their text; a
  statement whose RETURNING fails changes nothing.
- 16:01 UTC speed: softmax of the tile attention without a maximum pass
  (400 texts of 100 words 0.597 -> 0.570 s).
- 15:55 UTC wrong answers in correlated subqueries through FROM / WITH,
  duplicate names, brackets, RIGHT/FULL JOIN anywhere, IS TRUE, 1_000.
- 15:33 UTC embed method bert_int8: the 8-bit text model without AMX
  (VNNI, AVX2, NEON): 400 long texts 11.4 s (f32) -> 1.4-3.4 s.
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
2026-12-22 18:24 UTC, reflection 40 (build session after 9 commits).
- Deep checks: full checking run 6388/6388; fuzzer 3 x 10-15 min (35,736
  runs, 0 problems), now also mutating whole scripts so that statements
  find their tables.
- Gains: probes that build whole random programs (probe_nested,
  probe_conflict, probe_keyidx) found more wrong answers in an hour than
  a day of single features. Timing one-row statements on 1M rows showed
  a 1000x gap to SQLite that no benchmark has.
- Waste: a commit before the gate had finished (chain them); two bugs of
  my own that only the larger probe tables and small_limits.sh showed.
- Recurring: checks that fail quietly: small_limits.sh hid a crash behind
  a pipe (now pipefail); documented "known differences" that were gone.
- Design: fits. Table.rows as one array is the last thing that grows with
  the table on a change (0.4 ms at 1M rows).
- Next: 1. review exp/statements-parallel when it is ready; 2. fsync and
  commit path of single inserts (0.1 ms each) and server_commit_8, below
  its 3x target in some runs; 3. WITHOUT ROWID; 4. time other everyday
  statements on 1M rows (OFFSET pages, DISTINCT, IN lists, LIKE).
