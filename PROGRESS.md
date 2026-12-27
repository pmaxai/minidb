# Progress
Updated: 2026-12-27 03:46 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/index_numbers-idle merged as default 06:10 UTC 25 Dec)
Last run: unfinished: this run is still working (03:46 UTC 27 Dec); everything so far is pushed and passed the gate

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
- 03:46 UTC (27 Dec) joins with a second condition beside the equality that finds the rows, as in "each day with the day before" or "the week before", were 1.5-6 times slower than sqlite3's: now a level's other comparisons are tested on the column's copy for all rows found (joinbounds.c), several equalities, also with expressions, share one hash table (hashjoin.c), scalar subqueries by several keys are answered for all rows at once, and rows of one key that lie side by side no longer fool the estimates (300,000 rows, 60 per key: 890-2450 -> 105-320 ms, sqlite3 500-1300); window functions sort and compare by numbers that stand for the keys (winkeys.c: 95-125 -> 40-55 ms), rows of FROM subqueries and WITH tables lie in chunks (35 -> 22 ms); probe_join_bounds.py, probe_window_keys.py in the gate
- 02:02 UTC (27 Dec) reports over star joins further: DISTINCT (65 -> 7 ms), window functions over the groups (`rank() OVER (ORDER BY sum(x))`, totals), uncorrelated subqueries, and all of them in the server while others read; fix: rows missing where the sides of an OR read a table that comes later in the join, `(p.a = 3 AND r.a = q.a) OR (p.a = 4 AND r.b = 5)` with an index on p.a (old; the new row estimates uncovered it); probe_join_or.py with such ORs and CROSS JOINs; tools/all_probes.sh runs every probe with a new seed (7 min)
- 01:00 UTC (27 Dec) reports over a large table joined with others by their keys (sum of REALs by region, by category …) run on the large table alone, with lookups whose values are kept (starjoin.c: 500,000 rows 60-150 -> 2-26 ms; the first such query as long as before); fix: `expression IN (SELECT a NOCASE column)` compared as BINARY (since 00:14); tools/probe_star_join.py in the gate, with changes and rollbacks between the queries
- 00:14 UTC (27 Dec) joins of a large table with small ones that have conditions of their own: the keys that pass filter the large table's scan first (keyfilter.c: 500,000 rows with 125 of 5,000 80 -> 2.4 ms, by an expression 226 -> 12), long text lists tested by a bit first (9 -> 3.3 ms), rows per key from a sample that generated data cannot fool (a join by the wrong table 103 -> 3 ms); fix: groups of a FULL JOIN that WHERE makes an inner one had rows of NULLs (joingroups.c, old); tools/probe_key_filter.py in the gate
- 23:00 UTC (26 Dec) bulk changes of WITHOUT ROWID tables: the order found for the new rows also tells which keys are alone, so none is hashed, sorted input is not sorted again, and the table is merged instead of sorted (300,000 rows INSERT … SELECT 146 -> 70 ms, among as many others 339 -> 94, UPDATE of 50,000 keys 137 -> 33); probe_norowid.py with statements of up to 60 rows. Deep checks meanwhile: full checking run, fuzzer 10 min (6,260 scripts), few_rows.sh, 90 probes with new seeds: no difference
- 22:05 UTC (26 Dec) fixed parts of conditions go before they are planned (wherefix.c): `(5 IS NULL OR cat = 5)`, `cat = coalesce(5, cat)`, CASE, iif, NOT … use the index (nearest 10 of 100,000 vectors with such a filter 6.9 -> 0.05 ms); LIMIT 0 and WHERE 1 = 0 read nothing (norows.c: 5-290 -> 0.1 ms); fixes: wrong rows by (a, b) IN (a correlated SELECT) of more than 32 rows (a regression of 6293b21), unknown names in subqueries of UNION … ORDER BY … LIMIT and behind FALSE AND are errors again; tools/probe_where_fix.py in the gate
- 20:54 UTC (26 Dec) memory of correlated subqueries: what a run of a compound, of a query on a subquery in FROM (windows, DISTINCT, GROUP BY) or of an IN list allocates goes with it (20,000 runs over 300 rows: 100-1400 -> 11 MB, some ended with "needs more than 1536 MB" before) and later runs start from what the first bound (20-45% faster); tools/probe_memory.py in the gate; probe_own_index.py no longer counts ties
- 19:35 UTC (26 Dec) Queries on a UNION ALL (view, subquery, WITH table), alone or joined, go into its parts (fold_union.c), whose
  indexes, copies and searches then answer: two tables of 200,000 rows: count(*) 70 -> 0.1 ms, `… LIMIT 10` with any
  condition 9-87 -> 0.1; the nearest 10 of two tables with vectors 10 -> 0.6. **Two old crashes fixed**: `(subquery) NOT IN
  (0, 'b')` as a condition of a join with some rows; a correlated WITH table read twice at different depths. Also fixed: a
  result column's alias is known in the subqueries of WHERE, HAVING and ORDER BY; an UPDATE whose subquery reads the table
  through a view or a grouped subquery sees the rows changed before, where SQLite does; GROUP BY an alias or number that
  stands for a number, bound twice. Found by probe_nested.py with aliases and `--rows 40`, which was in no gate: now it is
  (both builds), as are tools/probe_union_all.py and probe_update_sub.py. New: tools/warm_shell.py (indexes and copies of
  our own before each query). unittests union_all, outer_alias, with_outer_names, update_through_view.
- 17:26 UTC (26 Dec) **Wrong order fixed** (since 13:38 today): on tables of up to 4,096 rows for which minidb had made an index of its
  own (joins had looked the column up), `WHERE e IN (…) ORDER BY e LIMIT n` gave the rows by rowid. Also: `ORDER BY x DESC`
  over such an index gave equal rows last to first (SQLite, which has no such index, sorts them), `max(x), id` the last
  row with the maximum; `b IN ('one')` with ORDER BY b DESC and an index walks forwards, as `b = 'one'` does.
  tools/probe_own_index.py (in the gate), and the gate now runs tools/few_rows.sh --short (a minute): a program that does
  from 4 rows on what others do from hundreds, with nine probes; it was what found this.
- 16:22 UTC (26 Dec) Searches filtered by other tables: a keyword search joined with tables whose conditions leave few rows starts
  from those rows (40,000 chunks: within one document 6.2 -> 0.15 ms, one owner's documents 6.4 -> 0.28, `rowid IN (SELECT few)`
  6.2 -> 1.3); a value in a JSON list (`'x' IN (SELECT value FROM json_each(tags))`, EXISTS) is an internal function (jsonhas.c:
  keyword 42 -> 2.4, count 42 -> 0.9, vector 9 -> 1.6 ms); what a costly condition said of a row is kept in joins (joinearly.c).
  **Wrong rows fixed**, found by the gate's random seeds: (1) old: a scalar subquery run for all keys at once grouped by the
  column's collation, not the comparison's (`(SELECT count(DISTINCT n) FROM t WHERE s.b = t.e)`, e NOCASE); (2) since 13:38
  today: a text column compared with an untyped column of an enclosing query (`x.b > o.d`) took its number for a text.
  New: tools/probe_search_filters.py, probe_collations.py (both in the gate), probe_affinity_lookup.py with all comparisons,
  lists, expressions and larger tables (now in the gate). unittests search_filters, sub_collations, untyped_bounds.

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
2026-12-27 02:00 UTC, reflection 52 (same run, 9 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (6,260 scripts, 0 problems); few_rows.sh, small_limits.sh, race
  detection clean; every probe with three new seeds: one real wrong answer, an old one that new row estimates uncovered
  (sides of an OR that read a later table; fixed).
- Gains: correlated subqueries keep their memory (1 GB -> 20 MB), fixed conditions folded, key filters and star joins
  (500,000 rows by the columns of three other tables: 60-150 -> 2-26 ms, beside sqlite3's 400-900).
- What keeps coming back: two commits brought a wrong answer each that the next gate's seeds found. So: tools/all_probes.sh
  with a new seed (7 min) before every push that changes a path that many queries share.
- Wasted: two gates stopped by known ties; one claim that a gate had passed before it had.
- Speed: nothing slower than on 26 Dec (alternating quick runs; differences of single runs were noise).
- Next: 1. window functions by columns; 2. scalar subqueries as lookups in star joins; 3. INTERSECT/EXCEPT … LIMIT ended
  early; 4. DELETE of all rows, INSERT OR REPLACE; 5. groups by long texts from the copies.
