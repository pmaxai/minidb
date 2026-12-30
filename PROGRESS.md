# Progress
Updated: 2026-12-30 05:42 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/index_numbers-idle merged as default 06:10 UTC 25 Dec)
Last run: unfinished: this run is still working (05:42 UTC 30 Dec); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
tools/races.sh (in the gate), tools/small_limits.sh, tools/few_rows.sh and
tools/arm64.sh ok; no gcc-12 here (tools/warnings.sh and tools/macos.sh instead: ok).
Benchmarks (02:00 UTC 29 Dec, medians of 3; at 20:10 UTC equal to an older build in turn, 2 cores, Intel Xeon @ 2.30GHz,
AVX-512 + AMX), full size, all ok: vec1m_r95 0.005 s (recall 0.972) | r99
0.004 (0.998) | exact 0.006 | vec_index_query 0.005 (0.979) | keyword 0.014 |
hybrid 0.010 | embed_docs_minilm 1.9 | embed_docs_potion 0.024 | load_rows 0.31 |
join3 0.007 | group_by 0.047 | server lookups 8 clients 1.7 million/s |
server_commit_8 1.7-3.2x one client. README.md has the table.

## Current task
None open. Small things left of "lookups that scan": GROUP BY and DISTINCT of an expression or NOCASE column
with a LIMIT by its index, joincost.c does not know indexes on expressions (it knows partial ones of columns).

## Done (latest 10, newest first)
- 05:42 UTC (30 Dec) fix and speed (150,000 orders, 20,000 users, 400,000 items, 2 cores; ms, SQLite in brackets). Fix (wrong order, since 27 Dec at least): `SELECT id FROM t WHERE b = 1 ORDER BY b DESC, id` in a process that has not read t yet, with an index on (a, b), gave the rows in the index's order. Speed in memory: a grouped join of a parent with its children, `SELECT o.id, sum(i.qty) FROM orders o JOIN items i ON i.order_id = o.id GROUP BY o.id`, as a star before anything is grouped first: 40-50 -> 9-14 (47-62), only counted 22-66 -> 2-30 (46-85); DISTINCT of several columns passes its rows on at once and `SELECT count(*) FROM (SELECT DISTINCT …)` keeps none of them (`unread_all`): 51 -> 14 (23), a join on two columns with a range walks the outer table in the order of the lookups: 125 -> 70 (67), 145 -> 87 (180). In a fresh process: what an index's data alone tells: `NOT IN (SELECT product_id FROM items)`, DISTINCT and count(DISTINCT) of an indexed column, EXISTS 14-22 -> 1.2-3 (1-13), the same asked for few rows, `WHERE user_id = 77 AND id IN (SELECT order_id FROM items)` 18 -> 1; grouped joins whose large table is not read into memory but passes by once with lookups in the others (`star_in_file`), or is grouped before the join: 45-125 -> 17-60 (11-640); groups by reals and texts of 150,000 values: keys by their bits or in an arena, no more of a row kept than is read, 2 MB pages for all that grows large (util.h `large_pages`): 37 -> 24 (19), 98 -> 65 (40). New probe `probe_cold_star.py`; `probe_cold_subs.py` with values and IN
- 03:23 UTC (30 Dec) fix and speed of processes that have not read their tables yet (150,000 orders, 20,000 users, 400,000 items; fresh process, ms; SQLite in brackets). Fix (wrong answers): a subquery that names `t.rowid` of a large table around it whose other columns are not read, `SELECT count(*) FROM d WHERE EXISTS (SELECT 1 FROM f WHERE f.id = d.rowid)`, found nothing: the name was bound to the key column, which such a pass left out; it always has its value now (UPDATE … WHERE EXISTS changed no rows so). `'x' IS NULL AND y` is false as written, as for SQLite, and such a 0 is no column's number in GROUP BY. A LEFT JOIN of json_each() stays one where WHERE compares its column (the order of the rows, as SQLite). Speed: correlated subqueries on a table in the file: the rows for the keys of all rows around are read at once and kept as an ordinary small table, also of a second table that joins the first (new `coldhold.c`): `(SELECT sum(qty) FROM items WHERE order_id = o.id)` for 5,000 orders 23 -> 5 (1.4), 25,000: 79 -> 17 (7), rows found by a pass 38 -> 9 (6), also in UPDATE; what they ask for all rows at once is known from the other conditions: 173 -> 70 (82). `WHERE EXISTS (…) ORDER BY id DESC LIMIT 20` 47 -> 1.1, a scalar subquery 152 -> 1.3, `GROUP BY user_id ORDER BY user_id LIMIT 10` 16 -> 1.1, descending 72 -> 1.1 (lead.c for one table). The page before a date, `WHERE placed_at < … ORDER BY placed_at DESC LIMIT 20`: 17-35 -> 5-8 (6-22). count(*), min() and max() side by side need no pass (new `ends.c`): 7 -> 0.2, in memory 0.6 -> 0.01 (3-6). A join in the order of its rowids, `ORDER BY a.id, b.id LIMIT 1`, stops at its first rows: four tables of 300 rows took 10 s and then failed for want of memory, now 1 ms; and what a join's conditions make for each pair of rows is let go of at once (32 million pairs: 490 -> 13 MB). Passes through large tables are read ahead by the other threads (new `blocks.c`): 25-33% less time on 2 cores. In memory: a join run for each row planned with a sample each time: 44 -> 5 ms for 1,000 rows (4). Neighbouring jobs of threads no longer share cache lines (a table read whole took 75 or 85 ms depending on where malloc had put them). Probes: new `probe_cold_subs.py`, races.sh with passes that threads read ahead; `probe_newest.py` and `probe_vec_groups.py` extended
- 20:04 UTC (29 Dec) speed: the newest rows, `ORDER BY placed_at DESC LIMIT 20` where no index has that order (150,000 orders, 20,000 users, 400,000 items; in memory / a fresh process, ms; SQLite 5-7, with a subquery, a join or groups up to 210). The best of the last rows are a bound for all others: a table 6.5 / 20 -> 0.4 / 5.6; pages far on (OFFSET 1000) 30 / 44 -> 1 / 8; with subqueries in the result 6.5 / 141-215 -> 0.5 / 6; joined with users 17 / 22-45 -> 0.6 / 5.5, with a condition on them 3-42 / 21 -> 1.5 / 7; grouped by the rows (`count(i.line) … GROUP BY o.id`) 5-17 / 150 -> 0.7-1.4 / 6. New `laterows.c`: the first rows' ids by a pass over their table alone, then the join, the groups or the subqueries for these; joins in memory begin with the first rows before they are planned, if the other tables' conditions leave enough of them. A pass over the file that reads few columns counts half before a table is read whole: statements that look at a table twice 21-23 -> 12 ms. New `tools/probe_newest.py` (gate). Gate ok.
- 18:59 UTC (29 Dec) speed: documents like another one, `SELECT b.doc_id, min(vec_distance_cosine(a.v, b.v)) … FROM chunks a JOIN chunks b ON b.doc_id <> a.doc_id WHERE a.doc_id = 5 GROUP BY b.doc_id ORDER BY 2 LIMIT 10`: each of the few vectors is searched for once and exactly, and the rows found are all that can count, in memory as from the file before (200,000 x 256, 8 chunks: 35 -> 19 ms, ten documents in a row the same). Rows within a distance are looked for in the 4-bit copy first where the lists do not leave few (2.2 -> 1.1 ms), and by the lists also beside other conditions. USAGE has the search forms that need no rewriting. Gate ok.
- 17:36 UTC (29 Dec) speed (since 15:22): searches whose tables are still in the file (a fresh process per query; 200,000 x 256, ms). First rows per group: `row_number() OVER (PARTITION BY d.lang ORDER BY distance)` with ORDER BY the group and LIMIT 210-270 -> 9-12 (in memory 41 -> 9), by a column of the large table 134 -> 16 (33 -> 9), the same for `min(distance) … GROUP BY`, also with conditions that hold subqueries (93-118 -> 15-33) and with OFFSET (300 -> 67). Mixed scores over a LEFT JOIN: a row without a partner makes a score NULL only where the expression says so, and whether there is one is asked (150-200 -> 11-26); CASE and coalesce() over such columns no longer count as NULL. DISTINCT, ORDER BY and plain passes take what an index has (40-60 -> 7-20), also when subqueries read the row (anti-joins 83 -> 13), and so do many rows looked up by rowids. A frequent word's hits: joined only with the rows the other conditions leave, all ranks at once after some thousand were asked for one by one, rowids with gaps found from their likely place (110-140 -> 35-60); a mix of rank and distance looks for the rows within its bound first. Exact searches sort only the first candidates (112 -> 81), and a joined search's second round takes as many rows as the first one says. Probes: `probe_mix_scores.py` (LEFT JOIN with and without gaps), `probe_cold_cover.py` (DISTINCT, subqueries, many rowids). Gate ok.
- 15:22 UTC (29 Dec) fix (since 11:39): on a table still in the file, without an index for it, `ORDER BY distance NULLS LAST LIMIT k` gave fewer rows than there are when fewer than k have a distance (a query vector of zeros: none). Speed, 200,000 x 256 (in memory / a fresh process, ms): groups whose key WHERE fixes, `min(distance) … WHERE d.lang = 'en' GROUP BY d.lang` 38 / 410 -> 8 / 15, `row_number() OVER (PARTITION BY d.lang ORDER BY distance)` 103 / 310 -> 10 / 45; query vectors from a subquery are known to the ways for groups, too; documents by their best chunk's rank with other aggregates (`min(rank), count(*)`, title) 9 / 130 -> 2.5 / 15; joins in the file look rows up by the keys of the source with the fewest; groups of an indexed column of the large table 66-118 -> 15 in a fresh process. Exact searches through the stored codes are charged to the table, so that a session that asks many reads it into memory. `tools/probe_search_mix.py` with more groups by rank, `tools/probe_file_exact.py` with NULLS LAST and vectors of zeros. Gate ok.
- 14:10 UTC (29 Dec) speed: scores with a keyword search's rank in them, `… FROM chunks_fts f JOIN chunks c ON c.id = f.rowid WHERE f MATCH 'word' ORDER BY 0.7 * (1 - distance) - 0.3 * bm25(f) DESC LIMIT 10`: the best row's rank bounds the distance of the first ones (`mixcap.c`), when many rows are found: 200,000 x 384, a word in 168,000 / 65,000 texts: 23 / 10 -> 1.4 / 1.6 ms, a fresh process 330 / 140 -> 60 / 110 (200,000 x 256: 180 -> 32). Where the other terms tell more than the distance (`+ 0.5 * boost`) each row's score is bounded by the vectors' 8-bit copies first (new `colbounds.c`): 16-17 -> 8-9 ms. A keyword search's rows from the file whose values nobody asks for lie in one block: 168,000 hits counted 10-15 -> 4.2 ms, joined for the nearest ones 35 -> 18. `colexpr.c` split (`colexpr_run.c`); `tools/probe_mix_scores.py` with ranks, wide terms, 18,000 rows. Gate ok.
- 13:00 UTC (29 Dec) speed: the first searches of a process on a table without a vector index (or where it is no help: `ORDER BY 1 - distance LIMIT 1000`, wide ranges) take all distances from the file on all cores and keep the nearest few thousand rows (new `filenear.c`), instead of row by row or after reading the table into memory: 200,000 x 256, 2 cores: `ORDER BY distance LIMIT 5` 65 -> 33 ms, scores, joins with documents and groups 140-240 -> 35, `WHERE distance < 0.8` 64 -> 34; two searches 195 -> 70, from the third on in memory as before. A selective filter is known from a look at 128 rows and goes the old way. `tools/probe_file_exact.py` drops the index in a third of its rounds; `tools/probe_triggers.py` leaves out scripts whose triggers double a table with every row (SQLite takes minutes, too). Gate ok (once failed on a rest known for long: an UPDATE whose subquery reads the changed table through a view that SQLite makes once).
- 11:39 UTC (29 Dec) fix and speed, searches of a process of its own. Fix: the mixed scores of 09:57 and the related documents of 28 Dec took the rows of an approximate search in the file for all nearest ones (their probes asked for recall 1): exact now, and the probes run at the default target. Speed: exact searches in the stored index go by what its 3-bit codes say for certain about each distance (new `ivf_sure.c`, `ivf_file_sure.c`; the angle between a code and what it stands for is stored, so a distance is known to ± 0.2 |e||w|, where a list's radius says ± |e||w|): 200,000 x 256 with overlapping clusters, `ORDER BY 1 - distance DESC LIMIT 5`, best documents, `row_number()` 180-220 -> 6-9 ms, `WHERE distance < 0.3` 65 -> 8, also with `ORDER BY pos LIMIT`, `BETWEEN` (in memory, too: 46 -> 1.7) and as a condition of IN and EXISTS; approximate searches read the second codes only of rows the first ones leave (6.7 -> 4). Fix (wrong answers, older): in a transaction that had changed a large table still in the file, `… WHERE id >= (SELECT max(id) FROM t)` read the table's old rows, once the subquery had read the table whole. New `tools/probe_file_exact.py` (gate). Gate ok.
- 09:57 UTC (29 Dec) speed: the first rows by a distance and other terms (`ORDER BY vec_distance_cosine(c.v, q) - d.created * 1e-10`, `… * CASE d.lang WHEN 'en' THEN 0.9 ELSE 1 END`, `0.8 * (1 - distance) + 0.2 * boost DESC`), which no index sorts by (new `mixcap.c`): the least and largest values of the other columns and the scores of the nearest rows, which a search finds, bound the distance of the first rows; only those within it get a score. 200,000 vectors of 256 numbers: 11-35 → 3-11 ms in memory, 54-92 → 5-32 in a fresh process (there the rows come from the search in the stored index, more of them until they are enough); 60,000 × 64: as before in memory, 8-17 → 2-12 in a fresh process. `tools/probe_mix_scores.py` (each query again with `+ 0 * random()`).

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
2026-12-29 20:40 UTC, reflection 56 (same run, 12 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (11,236 scripts, 0 problems); every method, small_limits.sh, arm64.sh.
- Gains, mostly the first query of a process on 200,000 chunks: groups, windows and mixed scores by a search (70-410 ->
  8-35 ms), exact searches by the short codes in the file (65-220 -> 5-9), keyword searches with ranks and joins (30-330 ->
  10-60), subqueries bound once (400 -> 86); in memory the first rows per group and mixed scores (11-103 -> 3-10).
- What keeps coming back: five wrong answers since 05:05, all of tables still in the file (rows of an approximate search
  taken for all, a second round on half a stand-in, NULLS LAST). Each new way through a stand-in has to know that rows may
  not be there. What found them: probes that ask the same in a new process for every query (cold_shell.py), a build with
  low limits, and two that make queries as an application does (probe_search_mix.py, probe_file_exact.py). None is left
  that a probe knows of.
- Design: which source of a join is filled first was a fixed order with one limit (1,000 keys); now a frequent word waits
  for the others. A real estimate per source (rows named, cost of a lookup, of a pass) would replace four such limits.
- What wasted time: a cap below which later searches look (no gain: the pass costs the same); raising limits one by one
  where the first estimate was wrong: measure what a phase costs (breakpoints with a clock) before changing a limit.
- Speed: full benchmarks alternately with 28 Dec (three times each, the million vectors ten times more): nothing slower. The
  machine is a tenth to a half slower tonight than at 02:00 UTC, for both versions.
- Next: 1. EXPERIMENTS ideas for the explorer below; 2. an automatic index for `column = constant` once scans have cost as
  much; 3. GROUP BY over UNION ALL by parts; 4. order of fills by estimates (cold_join.c); 5. everyday statements of an
  application with many small transactions, from a new process each.
