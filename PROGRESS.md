# Progress
Updated: 2026-12-24 22:50 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/vector_text-digits merged as default 22:50 UTC 24 Dec; exp/embed_queries-together in progress)
Last run: unfinished: this run is still working (22:50 UTC 24 Dec); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
`./build.sh threads` (probe_server clean), tools/small_limits.sh and
tools/arm64.sh ok; no gcc-12 here (tools/warnings.sh and tools/macos.sh instead: ok).
Benchmarks (19:00 UTC 24 Dec, medians of 3, 2 cores, Intel Xeon @ 2.10GHz,
AVX-512 + AMX), full size, all ok: vec1m_r95 0.005 s (recall 0.972) | r99
0.006 (0.998) | exact 0.008 | vec_index_query 0.007 (0.979) | keyword 0.016 |
hybrid 0.016 | embed_docs_minilm 3.3 | embed_docs_potion 0.043 | load_rows 0.52 |
join3 0.009 | group_by 0.110 | server lookups 8 clients 1.0 million/s |
server_commit_8 2.1-3.5x one client. README.md has the table.

## Current task
None open. Small things left of "lookups that scan": GROUP BY and DISTINCT of an expression or NOCASE column
with a LIMIT by its index, joincost.c does not know indexes on expressions.

## Done (latest 10, newest first)
- 22:50 UTC (24 Dec) three bugs in statements on tables that were not read yet (a
  process of its own, > 4096 rows): a transaction that deleted the last rows and then
  inserted replaced row 1 (since 21:40 UTC); INSERT OR REPLACE of a NULL that becomes
  a UNIQUE column's DEFAULT doubled it (since 21 Dec); a keyword search by rank with
  further conditions missed rows (since 12:40 UTC; tools/probe_fts_cold.py).
  exp/vector_text-digits merged as default (vectors in answers 3x, as text 16x faster,
  the same bytes). EXISTS over joins as a set (512 -> 134 ms on a file), ORDER BY
  created DESC, id LIMIT 20 of rows in time order 58 -> 38 ms.
- 21:40 UTC (24 Dec) writes of a process per statement (cold_write.c, cold_txn.c,
  table_for_def): with subqueries, FROM, SELECT, without an index and in transactions
  they read what they need of a large table (30-70 -> 3-9 ms at 200,000 rows), RENAME,
  DROP INDEX and ADD COLUMN no row (34-209 -> 3-7 ms). Two bad bugs on the way, both
  from 21 Dec: UPDATE … FROM on a table that was not read yet changed nothing or
  crashed; INSERT … SELECT from such a table stored damaged texts if a foreign key or
  a trigger ran a statement between. tools/probe_cold_write.py has transactions,
  foreign keys, FROM; unittests/file tests several processes on one file.
- 18:20 UTC (24 Dec) joins and lookups of a process per query (cold_join.c, lead.c,
  cold_index.c): ORDER BY … LIMIT of a join, also with GROUP BY, begins with the
  first rows of the table it orders by (200,000 posts: 38-295 -> 0.1-3 ms), counts
  from an index's entries, indexes stored again when a few hundred changes all over
  the table made them old (every lookup read the table: 20-100 -> 2-3 ms). Fixes:
  LEFT JOIN p … WHERE p.x IS NULL, ORDER BY … LIMIT along an old index; JSON of
  1000 levels, Inf / QNaN / SNaN, json_error_position() as sqlite3.
  tools/probe_cold_join.py. exp/vector_scan-prepared dropped (a shift of work).
- 16:30 UTC (24 Dec) exp/commits-wide merged as default (INSERTs of many rows or of
  texts that wait share a sync: vec_index_insert 0.056 -> 0.041 s, embed_docs_potion
  0.051 -> 0.041). Aggregates and GROUP BY keys that are computed (products, CASE,
  FILTER) from the column copies (colexpr.c): 200,000 rows 15-26 -> 3-7 ms (sqlite3
  12-170); IN over an indexed column of a large table by lookups, GLOB and instr()
  as LIKE. Fix: min() over an index in a file counted NULLs as found (the explorer's
  find, probe_cold_ends seed 122404).
- 16:20 UTC (24 Dec) correlated subqueries and updates (a second set of
  everyday queries next to sqlite3): runs after the first start from what that
  one bound (select.c run_again) and give their memory back: an EXISTS with a
  join over 200,000 rows no longer fails (too_complex), others 2-3x faster;
  views and subqueries in FROM of a correlated subquery are stored once (2,000
  rows: failed -> 12 ms); a subquery's value is a lookup key in WHERE and ON
  (3.2 s -> 3 ms); json_each per run 99 -> 23 ms; UPDATE with a subquery on its
  own table 180 s -> 0.24 s (dml_self.c); ORDER BY … LIMIT of joins by partial
  and collated indexes 60 -> 0.06 ms; a load of documents 1552 -> 1009 ms.
  Fixes: a window query's WHERE reading two levels out, EXISTS on the table an
  UPDATE changes, max() among equal NOCASE texts. tools/probe_rerun.py.
- 14:10 UTC (24 Dec) speed of filters: conditions with OR, NOT, IN (a list, a
  subquery), BETWEEN, IS, coalesce(), % are tested on the column copies, block
  by block (coltree.c): 200,000 rows 10-17 -> 0.7-2 ms (sqlite3 5-12), vector
  searches with them 3 -> 0.3 ms; json_extract, ->> and json_valid read the
  text without a tree (jsonskim.c: 110 -> 30 ms for 200,000, sqlite3 55-90),
  json_each per row 62 -> 12. Fixes: NOT INDEXED and INDEXED BY decide the
  order of the rows as in SQLite; `x -> '[0]'` is a path.
- 13:36 UTC (24 Dec) speed of vector searches as applications write them
  (tools/probe_vec_shapes.py's queries on 20,000 x 384, 200 of them: 1.0 -> 0.5 s):
  the nearest for each row of another table by row_number() OVER (PARTITION BY
  a.id …) as one search per row (nearest.c: 940 -> 40 ms for 200 rows); joins
  on a distance with conditions on either table (the planner puts the larger
  table inside: 50 -> 1 ms); conditions on distances last, also on columns of
  folded subqueries; numbers on rounded scores (score.c); slow conditions
  tested on the nearest rows first; round() without printf.
- 12:40 UTC (24 Dec) speed of keyword searches as applications write them
  (tools/probe_fts_shapes.py's queries on 10,000 documents: 200 of them 2.8-4.1 s
  -> 0.4 s, sqlite3 2.6): ORDER BY rank LIMIT k with further conditions tests the
  best rows first (4.8 -> 0.4 ms), count(*) of a MATCH from the postings (3.5 ->
  0.1 ms), MATCH by a text of an enclosing query or of another table of a join
  (access.c LP_MATCH: 60 -> 1 ms), snippet() only for the rows of the answer
  (collect.c: sort keys first), rank in joins from the forward index.
- 12:10 UTC (24 Dec) keyword search as applications write it: MATCH by the
  table's name when it has an alias, rank / bm25() / highlight() in subqueries
  that run again (both were errors), rank of a LEFT JOIN's missing row is NULL;
  the rank function can be set (INSERT INTO t(t, rank) …, rank MATCH 'bm25(10, 1)').
  Speed: bm25() with weights from the postings: 200 searches of 200,000 documents
  6.6 -> 1.0 s, one in a process of its own 148 -> 19 ms. Fix: word pairs are
  made when a load ends, not in the searches (keyword 0.036 -> 0.015 s, hybrid
  0.057 -> 0.013). The dump of an SQLite database loads, with fts5 tables (restore.c).
- 11:56 UTC (24 Dec) TEMP tables, views and triggers are a session's own
  everywhere (temp.c): in the server, TEMP triggers on stored tables, over USE
  BRANCH; changes to them take no lock. sqlite_sequence can be written.
  tools/probe_temp.py, probe_triggers.py --temp: 300,000 statements, 0 differ.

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
2026-12-24 19:10 UTC, reflection 47 (same run, 9 commits since the last).
- Deep checks: full checking run 6388/6388, fuzzer 10 min (7,696 scripts, 0
  problems), arm64, macOS, all methods: ok. small_limits.sh found a data race
  under the thread checker (narrow.c read what a commit writes, only for an
  estimate; since 21 Dec), warnings.sh four variables gcc 12 may warn about, one
  of them only since a function next to it moved: both fixed.
- Gains: everyday queries next to sqlite3, in one process and in a process each
  on a file (day.py, coldj.py in /tmp, now tools/probe_cold_join.py): whatever is
  10x slower is a hole in a plan, not a slow loop: 20-300 ms -> 0.1-3 ms each.
- probe_cold_join.py found two wrong answers in its first ten seconds, both older
  than the step it was written for (LEFT JOIN … WHERE p.x IS NULL in a process of
  its own). probe_cold.py has LEFT JOINs and IS NULL, but never on the same table.
- Returning kind of failure: what changed since an index was stored. Rows that
  count though they lie elsewhere, and indexes that age by pages while the rule
  counted rows. A probe on a file has to change rows of all pages now and then.
- Next: 1. the same everyday queries for writes and for the server; 2. the leading
  table's first rows for joins in memory (Ideas); 3. EXISTS with a join in it over
  a table in the file; 4. `(a, b) IN (SELECT …)` by an index.
