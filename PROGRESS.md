# Progress
Updated: 2026-12-25 18:55 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/index_numbers-idle merged as default 06:10 UTC 25 Dec)
Last run: unfinished: this run is still working (18:55 UTC 25 Dec); everything so far is pushed and passed the gate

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
- 14:25 UTC (25 Dec) random everyday queries on a file, a process each (tools/speed_fuzz.py
  --file): 28 -> 13 of 250 slower than sqlite3, process start included. A join finds the
  rows of a large table by the keys of a small one in one pass that keeps none of the
  others; a table without a row that passes ends the reading of the others; conditions are
  tested on the bytes of a row wherever they stand in WHERE (9.9 -> 2.7 ms); `id IS NULL`
  on a column without NULLs reads nothing.
- 13:25 UTC (25 Dec) a third serious fix in search: ORDER BY distance LIMIT with WHERE col
  IS NOT NULL AND …, without a vector index, let rows through that the rest of WHERE
  rejects if 512 rows or more had the same distance (or none). tools/probe_vec_topk.py
  had never searched its large tables (its INSERT failed); it does now, and it and seven
  other probes are in the gate. tools/probe_schema.py: random schemas with every clause,
  a process per statement, 60,000 answers, 0 differ now. Fixes from it: PRIMARY KEY columns
  of STRICT tables are NOT NULL; NULL keys that ON CONFLICT REPLACE gives their DEFAULT were
  placed wrongly in WITHOUT ROWID tables; an index of an expression compares texts by
  BINARY unless COLLATE stands outermost; RENAME COLUMN "null" replaced the word NULL in
  CHECKs and indexes; type mismatch on DEFAULT; details of the PRAGMAs.
- 12:55 UTC (25 Dec) random everyday queries again: a join with ORDER BY or GROUP BY of
  one of its tables and a LIMIT begins with that table, whatever the plan was (35 -> 0.5 ms),
  SELECT DISTINCT … ORDER BY … LIMIT keeps only the best rows (24 -> 1 ms), conditions,
  ORDER BY and LIMIT of a query over a view of UNION, INTERSECT or EXCEPT go into its
  halves (16 -> 1 ms), a constant that many rows of a table have is no way to look up its
  rows for each row of another one. ORDER BY terms that WHERE fixes are left out in joins.
- 12:10 UTC (25 Dec) two serious fixes that new seeds of the probes found: a search by a
  vector of zeros (cosine) over 16384 rows or more of which some have no vector wrote past
  its memory (crash or a wrong nearest row); a file with an index of more columns than its
  table (CREATE INDEX i ON t (a, a), or after DROP COLUMN) could not be opened again.
  Speed of random everyday queries (tools/speed_fuzz.py: three tables, 5-20 times
  faster than sqlite3 in all): DISTINCT that changes nothing is dropped (alike.c), DISTINCT
  and GROUP BY over joins with LIMIT read the first rows only, `a.b_id IN (SELECT …)` on a
  join is tested on the copies of the column and reaches the other table (11 -> 0.5 ms),
  count(DISTINCT x) in small groups 82 -> 24 ms, constants reach grouped subqueries
  through either side of the join condition, one radix sort for row positions.
- 10:06 UTC (25 Dec) a query in a process of its own that reads nothing but an index's first
  two columns (and the rowid) gets its rows from the stored index alone: 24 -> 5 us a
  lookup of 10 rows among 1M, joins that count partners x2.5. Fix: ORDER BY rowid DESC
  LIMIT n OFFSET m over more than a quarter of a table forgot the OFFSET when the table
  was read whole after earlier queries had passed through it (since 25 Dec 01:50).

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
