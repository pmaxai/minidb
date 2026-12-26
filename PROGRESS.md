# Progress
Updated: 2026-12-26 00:49 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/index_numbers-idle merged as default 06:10 UTC 25 Dec)
Last run: unfinished: this run is still working (00:49 UTC 26 Dec); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
`./build.sh threads` (probe_server clean), tools/small_limits.sh and
tools/arm64.sh ok; no gcc-12 here (tools/warnings.sh and tools/macos.sh instead: ok).
Benchmarks (17:50 UTC 25 Dec, medians of 3, 2 cores, Intel Xeon @ 2.10GHz,
AVX-512 + AMX), full size, all ok: vec1m_r95 0.005 s (recall 0.972) | r99
0.006 (0.998) | exact 0.008 | vec_index_query 0.007 (0.979) | keyword 0.018 |
hybrid 0.014 | embed_docs_minilm 2.66 | embed_docs_potion 0.042 | load_rows 0.42 |
join3 0.007 | group_by 0.044 | server lookups 8 clients 1.4 million/s |
server_commit_8 2.8-3.2x one client. README.md has the table.

## Current task
None open. Small things left of "lookups that scan": GROUP BY and DISTINCT of an expression or NOCASE column
with a LIMIT by its index, joincost.c does not know indexes on expressions.

## Done (latest 10, newest first)
- 00:49 UTC (26 Dec) speed (300,000 rows, before -> after): behind the columns of an index comes the
  rowid, so `b.cust = a.cust AND b.id > a.id` reads only those rows, in lookups, joins and correlated
  subqueries, as SQLite's plan does (the next row by id 1758 -> 594 ms, count of later rows 1703 ->
  458, NOT EXISTS 697 -> 280); ORDER BY text, date or computed value LIMIT 10 8.8 -> 1 (topkeys.c); joins on
  long texts with an index 520 -> 125 (a hash table instead, access.c hash_long_texts).
- 00:08 UTC (26 Dec) tools/few_rows.sh, new: the tests, around probes and gate probes on programs
  that do from 4 rows on what others do from hundreds or thousands (`ROWS_FROM(n)`, util.h): what
  would go wrong in large tables alone shows in the tests' small ones (3 seeds, 0 differ now). Wrong
  answers fixed: `a IN (SELECT textcolumn …)` over 2048 rows or more of a recursion or subquery whose a
  is an expression found nothing; INSERT … ON CONFLICT DO UPDATE of several rows that sets a key column of
  a WITHOUT ROWID table changed the wrong rows; JSON5 names with \uXXXX were "malformed JSON".
- 22:36 UTC (25 Dec) speed: pages of groups and different rows, many groups, set operations,
  bulk changes (300,000 rows, before -> after): SELECT DISTINCT a, b … LIMIT 5 44 -> 0.04 ms;
  GROUP BY note ORDER BY note LIMIT 5 120 -> 3 (src/topkeys.c: only rows with the k best keys);
  GROUP BY day, note HAVING count(*) > 1 222 -> 70, GROUP BY of texts and reals 110 -> 41,
  15 -> 3 (groupkeys.c, aggroups.c: up to 4 columns numbered from the copies; groupcut.c: HAVING
  and ORDER BY … LIMIT before the sort); UNION of ids 134 -> 29 (setops.c); WHERE x > 5 LIMIT 5 for the
  first time 4.7 -> 0.35 (no column copy for it); UPDATE of all rows 128 -> 45 (dml_plain.c);
  CREATE UNIQUE INDEX 188 -> 48. tools/probe_top_groups.py, new. Conditions on aggregates of a
  subquery go into its HAVING. Wrong answers fixed: after an UPDATE of keys of a WITHOUT ROWID table
  row by row, INSERT … ON CONFLICT could take a new key for an old one and drop the row;
  rank() OVER (… ROWS n PRECEDING) next to other windows numbered equal rows otherwise.
- 21:05 UTC (25 Dec) `--tables` for both around probes (the public tests' tables with other types,
  collations, constraints, keys), tools/probe_union_types.py and tools/around_errors.py (37,000
  broken statements: does the error fit SQLite's?), new. Wrong answers fixed: WITH RECURSIVE's
  columns took the affinity of the first select alone (a tree with a TEXT parent and an INTEGER id
  ended after its root); integers in a REAL column of a compound; a condition on a compound is
  tested as each select's own column compares, too; UPDATE OR REPLACE of a WITHOUT ROWID key;
  a LIMIT comes out of a UNION ALL only with equal affinities. Joins read inner tables that
  an index covers in its order. FROM WHERE …, t.* x and NATURAL without JOIN are syntax errors.
  tools/probe_recursion.py, new (0 of 80,000 differ): recursion goes by its columns' collations
  (duplicates, ORDER BY, the steps' joins); a graph walk written `edge e JOIN r` without an index
  8.7 -> 0.014 s; two reads of the table, aggregates and windows in a step, EXCEPT behind it are errors.
- 18:55 UTC (25 Dec) tools/around_changes.py, new: the public tests' tables with further
  indexes and triggers, and changes of all kinds between the tests' statements, vs sqlite3;
  over a million statements. Wrong answers fixed: on a table with a trigger, WITH in front of UPDATE,
  DELETE and upserts was not found in their WHERE and SET ("no such table"), and a subquery in SET ran for every row
  instead of once (UPDATE t SET n = (SELECT max(n) + 1 FROM t) numbered the rows; 6.7 ->
  0.055 s for 2000 rows and 100,000 read); ORDER BY name with SELECT *, f(name) AS name
  takes the column of *; a WITH table named like the table to change; changes() is 0 after
  a function failed in a change; an aggregate of the outer query in WHERE or ON is an error; UPDATE … FROM
  works on views. Partial indexes WHERE x IS NOT NULL serve `x <> 5`, `x + 1 > y` … (1.08
  -> 0.14 s); rows that ranges of expression indexes, COLLATE or LIKE find, and ORDER BY 1 with *,
  come in SQLite's order (92 -> 99% of such queries).
- 18:20 UTC (25 Dec) SELECT … FROM (SELECT … LIMIT n) ORDER BY x (or a window that sorts):
  SQLite merges the two, so that the LIMIT counts the sorted rows of all; minidb does the
  same now, under SQLite's conditions (src/fold.c limit_comes_out), through views, WITH and
  UNION ALL: tools/around.py puts a LIMIT into every query, 0 of 900,000 statements differ.
- 17:48 UTC (25 Dec) tools/around_vec.py, new: the same around the public tests of vectors, text
  models and hybrid search (sqlite3 gets the vector functions in Python, embed() from
  minidb): 60,000 statements, 0 differ. The ORDER BY of a subquery that is sorted or joined
  anyway is dropped, as in SQLite (its equal rows come as without it, and no sort).
- 17:15 UTC (25 Dec) tools/around.py, new: thousands of queries around every query of the
  public tests (in WITH, FROM, views, with groups, windows, joins with itself …) vs sqlite3;
  a million statements, and what it led to (tools/probe_using.py, probe_window_ties.py).
  Wrong answers fixed: JOIN … USING and NATURAL JOIN ignored a NOCASE or RTRIM column;
  row_number, lag, ntile … over GROUP BY numbered equal rows otherwise than SQLite (2% of
  such queries; groups take their directions from the window done first); json_array(c) and
  the like of a column c of a subquery, view or window put JSON in where SQLite puts a
  string, json_array(json_group_array(x) OVER ()) the other way round; a malformed JSON text that a
  subquery's or the query's own WHERE leaves out was still an error in a join's ON.
  `a.x IS b.y` finds its partners by index or hash table (30 -> 0.03 s) and in SQLite's
  order; subqueries and views with USING are merged into the query; equal rows of joins
  with ORDER BY … DESC come as in SQLite (now all of 11,000 with small tables).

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
   fts5vocab; compounds with a COLLATE term in ORDER BY or 4+ cores of
   mixed collations (probe_compound --coll 2 of 6400). The unique keys of
   indexes on expressions / partial ones (xindex.c) are kept through
   appends and in-place UPDATEs, made again after a DELETE.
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
2026-12-25 18:20 UTC, reflection 50 (same run, 13 commits since the last).
- Deep checks: full checking run 6388/6388, fuzzer 10 min (7,890 scripts, 0 problems),
  small_limits.sh (one limit of 10 ms missed on a loaded machine), every probe that is not
  in the gate once in two builds: ok, but for what probes themselves had wrong.
- Gains: queries put around the queries of the public tests (tools/around.py) found more
  in four hours than 500,000 random ones: USING without the column's collation, equal rows
  under windows over groups, JSON through subqueries, a LIMIT that SQLite takes out of a
  subquery, joins by IS (30 -> 0.03 s). Random tables had been the same few shapes.
- What keeps coming back: SQLite's merging of subqueries decides answers, not only speed
  (which rows a LIMIT keeps, the order of equal rows, JSON or text). src/fold.c now follows
  its rules for LIMIT, ORDER BY, USING; not for DISTINCT, groups and table functions.
- Wasted: ~40 min in gates stopped by probes whose own allowances were too narrow
  (probe_push, probe_join_shapes): a new probe first runs with 10 random seeds.
- Speed: nothing slower than on 24 Dec (alternating runs; tools/bench_reps.py for the
  searches of 3-5 ms); group_by 0.08 -> 0.044 s, embed_docs_minilm 2.9 -> 2.7.
- Next: 1. the same idea for changes: statements of the public tests on tables with extra
  indexes and triggers that do nothing; 2. top-k of groups when ORDER BY = GROUP BY; 3. the
  server under changes of the schema; 4. ADD COLUMN … DEFAULT without writing rows.
