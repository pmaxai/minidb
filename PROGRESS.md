# Progress
Updated: 2026-12-29 01:40 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/index_numbers-idle merged as default 06:10 UTC 25 Dec)
Last run: unfinished: this run is still working (01:40 UTC 29 Dec); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
tools/races.sh (in the gate), tools/small_limits.sh, tools/few_rows.sh and
tools/arm64.sh ok; no gcc-12 here (tools/warnings.sh and tools/macos.sh instead: ok).
Benchmarks (06:20 UTC 28 Dec, medians of 6, 2 cores, Intel Xeon @ 2.30GHz,
AVX-512 + AMX), full size, all ok: vec1m_r95 0.005 s (recall 0.972) | r99
0.005 (0.998) | exact 0.009 | vec_index_query 0.005 (0.979) | keyword 0.014 |
hybrid 0.010 | embed_docs_minilm 2.4 | embed_docs_potion 0.028 | load_rows 0.33 |
join3 0.007 | group_by 0.067 | server lookups 8 clients 1.4 million/s |
server_commit_8 2.4-3.1x one client. README.md has the table.

## Current task
None open. Small things left of "lookups that scan": GROUP BY and DISTINCT of an expression or NOCASE column
with a LIMIT by its index, joincost.c does not know indexes on expressions (it knows partial ones of columns).

## Done (latest 10, newest first)
- 01:40 UTC (29 Dec) speed: from the file (a fresh process, 96,000 × 64), rows within a distance (`WHERE vec_distance_cosine(v, q) < 0.4`, as a score, in joins, `IN` and `EXISTS`) come through the stored index if its centroids say they are few (new `cold_near.c`): 12-14 -> 1.6-3.8 ms, wide ones as before; chunks near several chunks of a document (pairs, per document, `row_number()` per chunk) 44-147 -> 2.5-3.5; documents by a subquery's best distance 20-55 -> 2-11, also over two tables (155 -> 1.7 in memory). fix (always there): the columns of a row subquery have no collation in a comparison (`(SELECT z, w FROM s) = (t.d, t.b)`, as SQLite 3.55). `probe_vec_cold.py` asks for thresholds, too.
- 00:21 UTC (29 Dec) speed: the row that a search starts from (`FROM chunks a, chunks b WHERE a.id = 7 ORDER BY distance`, `WITH q AS (SELECT v, tenant … WHERE id = 7)`, LIMIT 1) leaves FROM like a row of totals (`onerow.c`): from the file 70 -> 0.8-3 ms, in memory 5.6 -> 0.7; subqueries that read no row become their values in comparisons and MATCH (`wherefix.c`): `d.tenant = (SELECT tenant …)` 119 -> 3 ms, `MATCH (SELECT words FROM q)` 57 -> 0.9, hybrid searches with a table of the question 48 -> 1-2 (from the file); filters test several conditions a block at a time, the sharpest first, also over REAL columns (500,000 rows: `amount > 20 AND day < 100` 4.3 -> 0.5 ms, `id <> 5 AND cust = 7` 3.9 -> 0.6). fix: a condition went through an equality under the NOCASE of a UNION ALL's first part to its other parts (rows were missing)
- 22:46 UTC (28 Dec) speed: an item of one row beside a large table, `WITH p AS (SELECT avg(a) AS m …) … FROM t, p WHERE t.a > p.m` or a total to divide by, is no join any more (new `onerow.c`: its columns become subqueries; 500,000 rows: 28-75 -> 1.2-12 ms, shares of a total over a join 53 -> 7.5); conditions that read no row, `EXISTS (SELECT 1 FROM members WHERE user = 7)`, are worked out before the rest is planned (groups 41 -> 5 ms); documents by `(SELECT distance … ORDER BY 1 LIMIT 1)` 21 -> 0.3 ms. tools/probe_one_row.py (0 of 6,000 differ), in the gate
- 21:56 UTC (28 Dec) fix (wrong answers since 26-28 Dec, found by tools/wrap_all.sh over every probe): JSON made of constants inside an expression whose values have copies was taken for a text (`WHERE json_object('k', CASE … json_array() END) = '{"k":[]}'` found no row of large tables, GROUP BY split a group); a NOCASE column behind two UNION ALLs compared as BINARY; a column of expressions behind a UNION ALL in another UNION took a type from the wrong arm. speed: a WITH table read at several places, each with `=` or IN on a key: a query of its own per place (new `cteown.c`; grouped or numbered 500,000 rows read twice: 130-147 -> 0.6-1.2 ms); layers of queries on a UNION ALL (42 -> 0.06 ms); documents ordered by a subquery's best distance (new `subbest.c`, 5.4 -> 0.3 ms); EXISTS drops DISTINCT and ORDER BY (9 -> 0.03 ms). `probe_stacked.py` reads WITH tables twice, in the gate
- 19:50 UTC (28 Dec) fix (since 19:05): `LEFT JOIN … WHERE o.id IS NULL` in a view, subquery or WITH table folded into its reader crashed where another condition found the few rows (`WITH z AS (…) SELECT … WHERE c = 5`). speed: semi- and anti-joins by texts, too (100,000 users, 200,000 events: `email NOT IN (SELECT email FROM ev)` 63 → 2.4 ms, `NOT EXISTS` 27-37 → 2.3, `LEFT JOIN … IS NULL` 36 → 2.3): new textset.c, the inner column's texts as a hash table kept with its copy. unittests/sql/partners.sql; tools/wrap_all.sh wraps the queries of probe_near_caps and probe_lead_joins with their distances.
- 19:05 UTC (28 Dec) speed: rows with or without a partner (100,000 customers, 500,000 orders): `NOT EXISTS (SELECT 1 FROM orders o WHERE o.cust = c.id)` 12 → 0.2 ms, with `AND o.state = 'open'` 11 → 2 (with an index on cust 54 → 2), `id NOT IN (SELECT cust FROM orders)` 19 → 0.13, `id IN` 20 → 0.2, `LEFT JOIN … ON … AND o.state = 'open' WHERE o.id IS NULL` 72 → 2 (in a fresh process 137 → 25), `(SELECT count(*) …) = 0` 35 → 0.13, `EXISTS (… LIMIT 1)` 35 → 0.17: the integers of the inner column as bits, kept with its copy, tested block by block (new colset.c; antijoin.c turns the LEFT JOIN into it). Aggregates of the partners per row (`(SELECT count(*) FROM orders o WHERE o.cust = c.id) AS n … ORDER BY n DESC LIMIT 10`, `> 5`, `avg` by region) 57-60 → 14 (in a fresh process 170 → 95): all keys at once where every row asks. Documents with a chunk within a distance (`EXISTS`) 9.5 → 0.6. fix (since 14:17): the first row of each partition by a number, joined with another table under a LIMIT, could be another one of equal rows in tables of up to 4,096 rows. New tools/probe_semijoins.py.
- 17:01 UTC (28 Dec) speed: documents by their best chunk with a threshold or other aggregates beside it (`SELECT doc_id, min(distance) AS best, count(*) … GROUP BY doc_id HAVING best < 0.5 ORDER BY best LIMIT 10`, 96,000 × 64): with HAVING 5.1 → 0.19 ms, `count(*)` 3.4 → 0.22, `avg(distance)` 6.1 → 0.24, joined with the documents 9.1 → 0.21, as a subquery or WITH table under a join 4.8 → 0.25, over a WITH table of distances 5.4 → 0.29; in a fresh process 16-48 → 1.2-1.7: HAVING's bounds on min(distance) go to WHERE, the keys of the best groups are found first and then the rest of these groups only (new groupbest.c), and ORDER BY … LIMIT goes into a subquery that groups by the least distance (pushlimit.c, guess.c, which guesses larger before it asks for all). fix: the nearest pairs of more than eight vectors, one of them without a direction, left out its rows of NULLs (since 15:46); `fullkey` of JSON keys in JSON5 spellings.
- 15:46 UTC (28 Dec) fix: `SELECT d.name, min(bm25(f)) … FROM f, c JOIN d … WHERE f MATCH … GROUP BY d.name ORDER BY round(…) LIMIT` over many hits crashed (since 11:18: the keyword search was taken for the large table that the others hang on). speed: related documents (`min(distance)` between a document's chunks and all others `GROUP BY` … `ORDER BY` … `LIMIT 10` 195 → 1.3 ms, joined with the documents 85 → 1.3, the nearest pairs 13 → 1.2, `max(1 - distance)` 171 → 1.6; 96,000 × 64): the vectors of the small side are fetched, a few searches guess how far away the last wanted row is, and the query runs with that distance as a cap, again with a wider one if too few rows come (new nearcap.c). New tools/probe_near_caps.py, unittests/sql/best_hit_per_name.sql.
- 14:17 UTC (28 Dec) fix: a search in a fresh process over a view or subquery that joins its table with another crashed (`SELECT * FROM (… chunks JOIN docs …) WHERE tenant = 3 ORDER BY distance`, since 05:08); another process went on seeing rows that a DELETE had taken, where the table's tree shrank to a page from an earlier commit (since stage 15; found by a new seed of `probe_procs`: such a root is written anew now); small tables' rows under `(0 OR a = 0) OR b = 1` as SQLite 3.55. speed: the best chunk of each document (`row_number() … rn`, `WHERE rn = 1 ORDER BY distance LIMIT`) as a nearest-rows search also after `SELECT *`, joined with the documents or under other conditions (new guess.c: the first rows, all if they were too few): 60,000 chunks 10-36 → 0.15-0.3 ms, in a fresh process 33 → 1; `ORDER BY distance LIMIT` over a UNION ALL whose columns differ in type 13.5 → 0.12. `tools/wrap_all.sh` asks searches, too, and reads tables through subqueries; new `tools/probe_lead_joins.py`.
- 11:17 UTC (28 Dec) fix: `SELECT *` over a view or subquery with a join and a correlated subquery among its columns gave NULL or 0 for that column from 512 rows on (since 25 Dec); a condition below `FULL JOIN … USING`, or one with a column of the query around, got lost before a LIMIT (since 27 Dec); LIKE and `COLLATE BINARY` conditions went below GROUP BY, PARTITION BY and DISTINCT of values that are equal but differ (4 and 4.0, 'a' and 'A'); conditions on renamed or computed columns of a UNION ALL view compare as each arm's own column; collations of view columns, window results and `ORDER BY 2 COLLATE …`; NaN of sum() and avg() is NULL; a recursion in a subquery ends when its reader has enough (next business day per row). Found by the new `tools/wrap_all.sh`, which asks each query of every probe again inside others (CTEs, views, correlated subqueries, 640,000 questions). speed: conditions of any kind go down through views on views and into UNION ALL arms (one customer of a view on a window over 400,000 orders 29 → 0.03 ms, a UNION ALL view joined 125 → 0.04, `cust < 100 OR cust = 500` on such a view 43 → 0.25), results that nobody reads are not worked out (`count(*)` of a view with formatted columns and a lookup 42 → 8.6 ms; unread.c), nor those of EXISTS. Rows of joins and of tables made in subqueries come in SQLite's order (`tools/probe_sub_order.py`: 87 of 2,400 differed, now 1 of 3,000).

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
2026-12-28 06:30 UTC, reflection 54 (same run, 10 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (11,796 scripts, 0 problems); every method, small_limits.sh,
  arm64.sh clean; every probe with five new seeds, twice on a build with small thresholds.
- Gains: hybrid scores and searches over joins as queries on one table (9.4 -> 1.7 ms, 16 -> 2.3), best chunk per
  document with vectors missing (2.7 -> 0.2), searches with joins in a fresh process (50-95 -> 1-5 ms), bounds by angles.
- What wasted time and hurt: five wrong answers reached main in this stretch, alive for 1 to 20 hours, each in a path
  that a speed step had touched and each found by a new seed or a new probe, not by the gate (its seeds change, but
  its rounds are few). Now before the gate: `tools/few_rows.sh --probes` (every probe on small thresholds, 6 min), and
  for each new path a probe of its own with NULLs, gaps and ties (probe_errors, probe_keyword_star, probe_cold_search).
- Design: rows come in SQLite's order by a model of its planner; whatever changes WHERE or the direction of a walk
  has to say so to that model (Select.where_was, Scan.reverse). Two of the five were such.
- Speed: full benchmarks alternately with 27 Dec, both orders: nothing slower; load_rows, inserts, vector queries equal
  or a little faster.
- Next: 1. partitions and frames of windows over star joins; 2. grouped scores of hits in a fresh process (77 ms: the
  chunks' columns come from an index, their vectors are not needed); 3. window functions by columns; 4. EXCEPT and
  INTERSECT … LIMIT ended early; 5. WITH tables as partners.
