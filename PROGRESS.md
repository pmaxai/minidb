# Progress
Updated: 2026-12-26 19:35 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/index_numbers-idle merged as default 06:10 UTC 25 Dec)
Last run: unfinished: this run is still working (19:35 UTC 26 Dec); everything so far is pushed and passed the gate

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
- 14:13 UTC (26 Dec) Copies of expressions' values are made at the first use, on all cores, when most rows need them (JSON filter
  8 -> 4-7 ms the first time, 0.1 then), judged by what the other terms of WHERE leave; terms on columns are tested before
  them wherever they stand. DISTINCT and count(DISTINCT x) from the copies (60,000 rows: 3.4 -> 0.35 ms, per group 7.6 -> 0.9),
  groups by texts of up to 16 bytes without looking at the rows (day 1.6 -> 0.5), `(a, b) IN ((1, 'x'), …)` on the copies.
- 13:38 UTC (26 Dec) Filters of searches, 60 ways to write them (60,000 rows x 64, all now 0.05-0.15 ms when asked again): the
  values of expressions (`json_extract(meta, '$.lang') = 'en'`, `lower(name)`, `LIKE`, `strftime`) are kept as column copies
  once they were worked out for a table's worth of rows (computed.c: 7-16 -> 0.1 ms; also sums, GROUP BY, ORDER BY … LIMIT:
  8-12 -> 0.3 ms; switch `MINIDB_FILTER_SCAN=stored`); texts are told by 16 bytes and a hash instead of 8 bytes (dates, URLs:
  0.6 -> 0.1, `url = …` 6.4 -> 0.4 on 100,000); lists over columns with NULLs, `x > (SELECT …)`, `price < '10'` on the copies;
  repeated filters of any shape are remembered. `-O3` for the files with array loops (gcc -O2 made SIMD code of few):
  vec1m_build 81 -> 66 ms, group_by -10%. **Row order fixed** (since 09:58): an index minidb had made for itself gave
  `k IN (SELECT …)` over up to 4,096 rows in another order than SQLite. `tools/probe_computed.py`, unittests computed.
- 12:08 UTC (26 Dec) Permission filters: `EXISTS (SELECT 1 FROM acl a WHERE a.doc = c.doc AND a.usr = 42)` over a large table is
  run as `c.doc IN (SELECT …)` where that finds few values (existsin.c), and a search joined with such a table starts from
  the narrow side (select.c join_first): searches by EXISTS 2-8 -> 0.2 ms, by JOIN 3-28 -> 0.3-0.7. **Wrong rows fixed**
  (old): a condition with a subquery that reads only `t.rowid` of the one table counted as reading no row, so
  `WHERE EXISTS (… a.doc = t.rowid)` could give none. New: `tools/rowid_shell.py` reads `x.id` as `x.rowid` for any probe
  (in the gate), `tools/probe_exists_in.py`, unittests exists_in.
- 10:54 UTC (26 Dec) Search, all ways to write it (new tools/probe_vec_forms.py, in the gate: 51 forms, same rows, none slower than 12 times the plain one): with the distance only in ORDER BY, a query vector from a joined row, a WITH table, a subquery or an enclosing query was not put in as a constant, so all distances were computed (40,000 x 32: 3.8 -> 0.14 ms; one search per row of another table 122 -> 1.4 ms for 50); also through CROSS JOIN and `ON q.id = 5`; the best chunk of each of the nearest documents by row_number() (wintop.c `rn_lead`: 2.2 -> 0.1 ms); `c.id IN (SELECT … ORDER BY distance LIMIT 3)` per query by lookups (joinor.c: 12,300 -> 2.4 ms); FROM subqueries that read the row around their query are folded (fold.c `star_out`). Bugs found by it: a join's `ORDER BY v NULLS LAST LIMIT n` gave the NULLs first where an index on v was walked; UPDATE … RETURNING gives rows by rowid, as SQLite; the index an UPDATE goes by counts WHERE's columns only; `x IN (5)` is `x = 5` for the order of joins. New tools/probe_window_lead.py; unittests/sql/vec_forms.sql, update_order.sql.
- 09:58 UTC (26 Dec) Joins by an OR or a list with columns (joinor.c): each side is looked up by its index, the rowid, a hash table or a range (20,000 × 20,000 rows: `u.y = t.b OR u.id = t.u` 20,843 -> 7 ms, LEFT JOIN 22,282 -> 13, `u.x IN (t.a, t.b)` 4,033 -> 3, users/messages by `u.id IN (m.sender, m.receiver)` 593 -> 0.9; sqlite3 8, 13, 4, 42); joinown.c counts such lookups; correlated subqueries on one table, too (sublookup.c: UPDATE with a count 200 -> 0.6 ms, sqlite3 137; EXISTS 44 -> 5). Order of the rows as SQLite's where nothing sorts them: constants put in the place of equal columns (`u.x = t.a WHERE t.a = 2`), lists out of ORs, ORs over several indexes at every level, loops walked backwards at every level: 590 -> 12 of 3,600 random joins in another order. New tools/probe_join_or.py (in the gate), unittests/sql/or_joins.sql.
- 08:49 UTC (26 Dec) small tables give the rows of an OR over several indexes in SQLite's order (its MULTI-INDEX OR: side by side,
  joinsides.c; what follows from ORs and lists of row values in the model of its planner: jointerms.c): of 24,000 random
  conditions 2 differ (before: two of three with such an OR). Speed: ORs of more than 256 sides 237 -> 0.5 ms, each side tests
  its own rows (300 cities 211 -> 1.6 ms), 10,000 pairs in `(a, b) IN (…)` 18 s -> 41 ms. `tools/probe_or_order.py`,
  unittests or_sides.
- 08:20 UTC (26 Dec) json_object(), json_array() and the json_group_… aggregates write their text at once (jsonput.c) instead of
  building a tree, and texts are marked as JSON only where the parser cannot see who reads them: 60,000 nested objects
  68 -> 19 ms (SQLite 21), json_group_array(json_object(…)) 47 -> 13. Sets of app-like queries (forum, bank, shop: 150
  statements on 100,000-300,000 rows) agree with sqlite3. Fuzzer on the new code: 8,064 scripts, 0 problems.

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
2026-12-26 13:38 UTC, reflection 51 (same run, 17 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (8,073 scripts, 0 problems); tools/few_rows.sh found the row order
  of `k IN (…)` over an index of our own (fixed), nothing else; probe_server_reads with race detection clean.
- Gains: one search asked in all the ways people write it (51 forms, then 60 filters, permission tables): cases 20-5000 times
  slower than the plain form, each a general gap (constants put in too late, no copy of a JSON field's values). Two wrong
  results found on the way were old: `EXISTS (… = t.rowid)` and `ORDER BY v NULLS LAST` in joins.
- What keeps coming back: a fast way that knows only plain columns. A stand-in that rewrites statements (rowid_shell.py,
  30 lines) tests every such way at once with the probes that are there: cheaper than new probes.
- Wasted: two gates stopped by random seeds that showed old, rare differences.
- Speed: nothing slower than on 25 Dec (nine alternating quick runs).
- Next: 1. the same sets of forms for keyword and hybrid searches (done 16:22 UTC); 2. INTERSECT/EXCEPT … LIMIT ended early;
  3. DELETE of all rows, INSERT OR REPLACE; 4. groups by long texts from the copies.
