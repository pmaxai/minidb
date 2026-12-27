# Progress
Updated: 2026-12-27 23:22 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/index_numbers-idle merged as default 06:10 UTC 25 Dec)
Last run: unfinished: this run is still working (23:22 UTC 27 Dec); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
tools/races.sh (in the gate), tools/small_limits.sh, tools/few_rows.sh and
tools/arm64.sh ok; no gcc-12 here (tools/warnings.sh and tools/macos.sh instead: ok).
Benchmarks (12:05 UTC 27 Dec, medians of 3, 2 cores, Intel Xeon @ 2.30GHz,
AVX-512 + AMX), full size, all ok: vec1m_r95 0.005 s (recall 0.972) | r99
0.005 (0.998) | exact 0.009 | vec_index_query 0.006 (0.979) | keyword 0.015 |
hybrid 0.010 | embed_docs_minilm 3.0 | embed_docs_potion 0.028 | load_rows 0.37 |
join3 0.007 | group_by 0.046 | server lookups 8 clients 1.4 million/s |
server_commit_8 2.6-3.7x one client. README.md has the table.

## Current task
None open. Small things left of "lookups that scan": GROUP BY and DISTINCT of an expression or NOCASE column
with a LIMIT by its index, joincost.c does not know indexes on expressions (it knows partial ones of columns).

## Done (latest 10, newest first)
- 23:22 UTC (27 Dec) joins of chunks with their documents as a search or a score on the chunks alone, also per outer row (starjoin.c `star_near`: time-decay score 16 → 2.3 ms, `d.tenant IN (…)` per row 0.6 → 0.2 ms); the loops' costs ask the vector index what a distance cap reads and count all equalities (joinown.c; 600 random statements 6.9 → 4.1 s); a kept plan is made again after 16 runs; distance caps before long `IN (SELECT …)` lists (8.7 → 1.9 ms)
- 19:27 UTC (27 Dec) an index on a filter's column no longer slows searches down: a range that keeps many rows goes by the vectors' lists, the condition tested on copies of its columns (960,000 rows, `day >= x`: 30-140 -> 0.25-0.6 ms; `count(*)` under a distance 10 -> 0.25); distances as values are worked out for whole blocks on all cores (`avg(distance)` 9 -> 2.4 ms, `ORDER BY 0.7 * d1 + 0.3 * d2` 12 -> 3.1, `(1 - d) * exp(-age)` 11.6 -> 1.7); EXISTS under a distance tries some rows first (15 -> 3 ms), as a list in joins 251 -> 1.6; MATCH tested row by row marks its rows. Fixed: a crash where statements side by side work with more than 8 expressions of a table (its copy was put out meanwhile), `WHERE CAST(x AS TEXT)`, which of equal rows come (small LIMITs, partial indexes, lookups per row: 0.8 -> 0.1% unlike SQLite). New: tools/random_search.py, probe_tie_rows, probe_vec_ranges, probe_vec_values
- 14:57 UTC (27 Dec) searches over joins ask first whether the join by its keys finds its few rows sooner than joining the nearest ones (within a document 0.9-3.4 -> 0.05 ms; `(SELECT min(distance) … WHERE f.q = q.id)` per row 3.3 ms -> 4 us); lists that depend on the row around (`c.id IN (SELECT … WHERE f.q = q.id)`) lead to the rows by key (> 10 s -> 8 ms); joins of 3-5 tables by a key they share come in SQLite's order of rows (88.4 -> 99.9% of 2,549 random joins; `a.k = c.k` derived, SQLite's cost model fitted to 10,000 of its plans), four tables 100 -> 0.06 ms; window keys of few different texts by a dictionary (118 -> 90 ms); tools/probe_row_lists.py, probe_join_keys.py in the gate
- 12:29 UTC (27 Dec) reflection 53 (below); two races between sessions that read (counters copied with a table's definition; the list of column copies searched without its lock, since star joins of 27 Dec) fixed; tools/races.sh (`-fsanitize=thread`, 2-3 minutes) in the gate, probe_server_reads.py with subqueries as lookups, partners without keys and vectors of the same kind; README benchmarks of 12:05 UTC; all modules and tools named in the documents
- 11:33 UTC (27 Dec) nearest rows and near pairs of the same kind (`JOIN b ON b.topic = a.topic …`): the rows that the index finds go through the int8 copy together, also in EXISTS and count(*) of a subquery, and the equality is a condition of each search for the nearest rows by min() or a window (20,000 rows of 128 dims in 10 topics: 2340 -> 253 ms, 2880 -> 251, 1150 -> 270, 1630 -> 280, 3030 -> 660); the MINIDB_ variables are read once per process
- 10:46 UTC (27 Dec) rows added behind a table that is in the file no longer make a commit write the whole table again (196,000 rows into 400,000: 169 -> 78 ms, 60 -> 20 MB); refactor: scan.c, eval.c, dml_change.c and coltree.c split (sources.c, evalin.c, dml_delete.c, coltree_make.c; same results and speed); the gate runs tools/warnings.sh and tools/macos.sh on the sources that changed (a function called open() would not have compiled on macOS); probe_colagg, probe_colexpr, probe_or_order and probe_exprs no longer report what is left open
- 09:33 UTC (27 Dec) `ALTER TABLE … ADD COLUMN … DEFAULT` leaves the rows in the file as they are (the column keeps the value of rows that end before it: `Column.fill`, docs/STORAGE.md; catalog format 5, which older programs refuse): a process of its own 0.8 s -> 2 ms at 500,000 rows, in a session that read the table 249 -> 33 ms; ADD COLUMN and DROP COLUMN make rows anew in chunks, column indexes stay (147 -> 33 ms); tools/probe_added_columns.py in the gate
- 08:40 UTC (27 Dec) the partners of star joins and of subqueries as lookups need no declared key any more: a column whose values are found all different will do (keyidx.c `key_found`, kept per version of the table), as in tables loaded from files (reports over 400,000 rows without any key: 73 -> 11, 133 -> 10, 55 -> 4 ms, sqlite3 160-600)
- 08:11 UTC (27 Dec) scalar subqueries that find one row by its key, `(SELECT region FROM store WHERE id = s.store_id)`, are columns as good as the table's own in grouped queries, filters and ORDER BY (starjoin.c `mapped_sub`; 300,000 rows: groups by one 24 -> 1.7 ms, sqlite3 115; filters 18 -> 0.1-1.7; the first query mostly 5-10 times faster, too), joins sorted by a column from beside the large table 20 -> 5-9 ms; fix: grouped joins by a UNIQUE text key missed rows whose key is a BLOB (since 01:00 today; found by the extended probe_star_join.py); fix: digits of a number behind the 19th or 20th are not read, as in SQLite (one unit in the last place, 1 of 2,000 such numbers); probe_upsert.py asks SQLite 3.45 where 3.55 answers otherwise
- 07:18 UTC (27 Dec) the nearest row of another table for each row written as `SELECT a.id, b.id, min(vec_distance(a.v, b.v)) … GROUP BY a.id` is a search per row (1,020 -> 59 ms; nearest_of_each in group.c); conditions compute only what decides them, as in SQLite (evaltest.c: behind a NULL side of AND and BETWEEN, before `OR 1`): a part that would fail there is no error any more; fix: vertical tab and form feed before a number in CAST AS INTEGER and the bit operators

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
2026-12-27 12:15 UTC, reflection 53 (same run, 10 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 9 min (8,553 scripts, 0 problems); every method, few_rows.sh,
  small_limits.sh, arm64.sh clean; every probe with seven new seeds: what they still reported were versions of
  SQLite that part, or orders left open (those probes know it now). Race detection found two races, one a day old, one of
  27 Dec (a list of column copies searched without its lock): fixed, and tools/races.sh is part of the gate now.
- Gains: reports by star joins, subqueries as lookups, tables without keys (55-133 -> 2-11 ms); nearest rows and
  near pairs, also of the same topic (1-3 s -> 0.05-0.3); ADD COLUMN … DEFAULT without writing rows.
- What keeps coming back: new paths miss a kind of value that an older one had (BLOB keys in star joins: wrong for 7
  hours). A probe that only repeats the shapes of the feature does not find it: setups with odd values in every column do.
- Found late: a source that would not compile on macOS (since the night). The gate runs macos.sh and warnings.sh on changed
  files now, and stopped a warning of gcc 12's kind at once.
- Speed: full benchmarks alternately with 26 Dec: nothing slower; vector searches 5-30% faster, group_by 73 -> 46 ms.
- Next: 1. window functions by columns; 2. partitions of a window by a star join's column; 3. EXCEPT/INTERSECT … LIMIT
  ended early; 4. rows that REPLACE deletes while an UPDATE still reads them (one of 660,000 probe statements); 5. WITH
  tables as partners.
