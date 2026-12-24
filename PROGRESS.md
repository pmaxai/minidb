# Progress
Updated: 2026-12-24 06:22 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/vector_index-tables and -qplanes merged 03:44 UTC 24 Dec)
Last run: unfinished: this run is still working (03:44 UTC 24 Dec); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
`./build.sh threads` (probe_server clean), tools/small_limits.sh and
tools/arm64.sh ok; no gcc-12 here (tools/warnings.sh and tools/macos.sh instead: ok).
Benchmarks (00:25 UTC 24 Dec, medians of 3, 2 cores, Intel Xeon @ 2.10GHz,
AVX-512 + AMX), full size, all ok: vec1m_r95 0.006 s (recall 0.972) | r99
0.007 (0.998) | exact 0.010 | vec_index_query 0.009 (0.979) | keyword 0.019 |
hybrid 0.016 | embed_docs_minilm 3.3 | load_rows 0.50 | join3 0.007 |
group_by 0.110 | server lookups 8 clients 0.9 million/s | server_commit_8 3.8x
one client. README.md has the table.

## Current task
None open. Small things left of "lookups that scan": GROUP BY and DISTINCT of an expression or NOCASE column
with a LIMIT by its index, joincost.c does not know indexes on expressions.

## Done (latest 10, newest first)
- 06:22 UTC (24 Dec) foreign keys (fkey.c …): REFERENCES and FOREIGN KEY were
  skipped and lost; now kept, shown and, after PRAGMA foreign_keys = ON,
  enforced as in SQLite (all actions, deferred, to the table itself, DROP
  TABLE). tools/probe_fkeys.py: 3 million random statements, 0 differ (also a
  server, files, a process per statement). Actions run for all rows of a table
  at once where nobody can tell: a tree of 100,000 rows goes in 13 ms (row by
  row 806, SQLite 235). NEW.x and OLD.x in triggers have their column's collation.
- 05:05 UTC (24 Dec) speed: a search parsed its query vector's text twice (once
  for the index, once for the distances shown): 60,000 rows 68 -> 61 us a
  search; an ORDER BY term written out as in the result list is computed once
  (distance twice: 79 -> 61 us; ORDER BY sum(v): 16 -> 11 ms).
- 04:33 UTC (24 Dec) CREATE TRIGGER (trigger.c) and fts5 tables with external
  content (content = 'docs', 'rebuild', 'delete', 'delete-all'): the usual
  way to a keyword index over an existing table works now. Triggers run
  statements inside statements, row by row; tables without cost nothing.
  tools/probe_triggers.py: 600,000 random statements against SQLite, also
  through a server, with parameters, a process per statement and on files:
  0 differ but one (a subquery SQLite runs once per statement).
- 03:34 UTC (24 Dec) proposal merged: exp/vector_index-tables (first codes scanned
  by tables: searches below recall 1 x1.35-1.55 on processors without AVX-512
  VPOPCNTDQ, default there; with it level, planes stay). Unit tests are in the
  gate now (test_realtext had failed unseen for an hour).
  exp/vector_index-qplanes merged as default, too (the query's planes with
  AVX2: 1.9 us less per search below recall 1, 60,000 rows x1.06-1.10).
- 03:09 UTC (24 Dec) a REAL as text has SQLite's digits, all of them (2.6
  million numbers of 11 classes, before 1-7% of a class differed;
  tools/realtext.py, in the gate). HAVING on GROUP BY keys: comparisons
  become part of WHERE (HAVING k = 17, 200,000 rows: 1.8 ms -> 10 us, by the
  index), others are checked before the sums are finished, so groups they
  drop cannot overflow (tools/probe_having.py: 75,000 queries, 0 differ).
  A damaged row count in the file could make a DELETE run for hours
  (bt_slice says now when rows are missing; fuzz_file.py damages inner nodes).
- 01:55 UTC (24 Dec) proposal merged as default: exp/vector_index-relsample (the
  estimate's sample relative to its lists' means: searches below recall 1
  x1.03-1.09, 200,000 rows now by groups, too).
- 01:17 UTC (24 Dec) errors: two swapped letters count as one edit and names as
  close are all suggested (conut() gave concat(), dtae() tan()); fts5, JSON
  aggregate, window and table functions are suggested, too; 45 errors that
  only said "check the statement" say the way out now; a wrong number of
  values names the columns. tools/probe_typos.py: 8,195 misspelt names in the
  tests' queries, 742 problems -> 0 (in the gate). A wrong table name before a
  column (u.id) says what the tables of FROM are called; SELECTs of another
  number of columns are pointed to themselves, not to the line before.
- 00:55 UTC (24 Dec) fix: distances of vectors of 32 or more dimensions with
  numbers beyond 1e18 were NULL or infinite, with ones below 1e-20 wrong (sums
  in 32 bits; distance.c computes those again in 64). tools/twist_shell.py:
  the same work in roundabout ways (rollbacks, branches, views, style); all
  four stand-ins also work in a conversation; in the gate.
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
   WITHOUT ROWID tables (rows in key order), TEMP triggers on stored
   tables, ALTER TABLE that rewrites triggers, TEMP tables in the server, a stored rank function of fts5 tables; GROUP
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
7. Window functions with text or 3+ keys still sort with compare_keys
   (integer keys: records since 02:57 UTC, 22 -> 10 ms on 50k rows).

## Parked (tried 3 times)

## Disputed tests
- Not a test: SPEC "SQL behaviour" says a REAL turned into text uses the
  shortest digits that read back; the tests are "generated from real
  SQLite" 3.52+ (they expect (0.1 + 0.2) || '' = 0.30000000000000004,
  which older SQLite prints as 0.3), and 3.52+ prints 17 digits unless a
  short number is behind them (1/3.0 -> 0.33333333333333332). minidb
  follows real SQLite since 2026-12-19, digit for digit since 2026-12-24.

## Reflection (latest only; older ones in docs/history.md)
2026-12-24 00:20 UTC, reflection 45 (same run, 13 commits since the last).
- Deep checks at 23:55 UTC: full checking run 6388/6388, fuzzer 15 min
  (11,035 scripts, 0 problems), small_limits, threads, arm64, all 30 methods,
  the full run on builds that see no AVX2, no AVX-512, no AMX: ok.
- Gains: speed first (transactions, single changes, queries in a process of
  their own: 10-100x), then 9 wrong answers or crashes found in 4 hours by
  running old probes in new ways: stand-ins for the program (a process per
  query, literals as parameters, a server), damage aimed at the pages'
  fields, other compile settings, macOS's types.
- Lesson: three of the nine were this run's own (23 Dec 17:42-20:32), each in
  a new short cut for tables still in the file, each past a green gate. A new
  short cut needs the stand-ins at once, not a probe of its own only (which
  asks what its author thought of).
- Waste: chasing the order of ties; SQL leaves it open and SQLite's own
  versions differ.
- Next: 1. compounds and joins with ORDER BY … LIMIT that read everything
  (probe_slow: INTERSECT 2 ms against 0.02); 2. the text model with FP16
  (Ideas, for the explorer); 3. groups of a join of large cold tables.
