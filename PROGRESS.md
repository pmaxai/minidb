# Progress
Updated: 2026-12-29 17:36 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/index_numbers-idle merged as default 06:10 UTC 25 Dec)
Last run: unfinished: this run is still working (17:36 UTC 29 Dec); everything so far is pushed and passed the gate

## Status
stages 1-16: full run 6388/6388, also with the checking build. `CC=clang`,
tools/races.sh (in the gate), tools/small_limits.sh, tools/few_rows.sh and
tools/arm64.sh ok; no gcc-12 here (tools/warnings.sh and tools/macos.sh instead: ok).
Benchmarks (02:00 UTC 29 Dec, medians of 3, 2 cores, Intel Xeon @ 2.30GHz,
AVX-512 + AMX), full size, all ok: vec1m_r95 0.005 s (recall 0.972) | r99
0.004 (0.998) | exact 0.006 | vec_index_query 0.005 (0.979) | keyword 0.014 |
hybrid 0.010 | embed_docs_minilm 1.9 | embed_docs_potion 0.024 | load_rows 0.31 |
join3 0.007 | group_by 0.047 | server lookups 8 clients 1.7 million/s |
server_commit_8 1.7-3.2x one client. README.md has the table.

## Current task
None open. Small things left of "lookups that scan": GROUP BY and DISTINCT of an expression or NOCASE column
with a LIMIT by its index, joincost.c does not know indexes on expressions (it knows partial ones of columns).

## Done (latest 10, newest first)
- 17:36 UTC (29 Dec) speed (since 15:22): searches whose tables are still in the file (a fresh process per query; 200,000 x 256, ms). First rows per group: `row_number() OVER (PARTITION BY d.lang ORDER BY distance)` with ORDER BY the group and LIMIT 210-270 -> 9-12 (in memory 41 -> 9), by a column of the large table 134 -> 16 (33 -> 9), the same for `min(distance) … GROUP BY`, also with conditions that hold subqueries (93-118 -> 15-33) and with OFFSET (300 -> 67). Mixed scores over a LEFT JOIN: a row without a partner makes a score NULL only where the expression says so, and whether there is one is asked (150-200 -> 11-26); CASE and coalesce() over such columns no longer count as NULL. DISTINCT, ORDER BY and plain passes take what an index has (40-60 -> 7-20), also when subqueries read the row (anti-joins 83 -> 13), and so do many rows looked up by rowids. A frequent word's hits: joined only with the rows the other conditions leave, all ranks at once after some thousand were asked for one by one, rowids with gaps found from their likely place (110-140 -> 35-60); a mix of rank and distance looks for the rows within its bound first. Exact searches sort only the first candidates (112 -> 81), and a joined search's second round takes as many rows as the first one says. Probes: `probe_mix_scores.py` (LEFT JOIN with and without gaps), `probe_cold_cover.py` (DISTINCT, subqueries, many rowids). Gate ok.
- 15:22 UTC (29 Dec) fix (since 11:39): on a table still in the file, without an index for it, `ORDER BY distance NULLS LAST LIMIT k` gave fewer rows than there are when fewer than k have a distance (a query vector of zeros: none). Speed, 200,000 x 256 (in memory / a fresh process, ms): groups whose key WHERE fixes, `min(distance) … WHERE d.lang = 'en' GROUP BY d.lang` 38 / 410 -> 8 / 15, `row_number() OVER (PARTITION BY d.lang ORDER BY distance)` 103 / 310 -> 10 / 45; query vectors from a subquery are known to the ways for groups, too; documents by their best chunk's rank with other aggregates (`min(rank), count(*)`, title) 9 / 130 -> 2.5 / 15; joins in the file look rows up by the keys of the source with the fewest; groups of an indexed column of the large table 66-118 -> 15 in a fresh process. Exact searches through the stored codes are charged to the table, so that a session that asks many reads it into memory. `tools/probe_search_mix.py` with more groups by rank, `tools/probe_file_exact.py` with NULLS LAST and vectors of zeros. Gate ok.
- 14:10 UTC (29 Dec) speed: scores with a keyword search's rank in them, `… FROM chunks_fts f JOIN chunks c ON c.id = f.rowid WHERE f MATCH 'word' ORDER BY 0.7 * (1 - distance) - 0.3 * bm25(f) DESC LIMIT 10`: the best row's rank bounds the distance of the first ones (`mixcap.c`), when many rows are found: 200,000 x 384, a word in 168,000 / 65,000 texts: 23 / 10 -> 1.4 / 1.6 ms, a fresh process 330 / 140 -> 60 / 110 (200,000 x 256: 180 -> 32). Where the other terms tell more than the distance (`+ 0.5 * boost`) each row's score is bounded by the vectors' 8-bit copies first (new `colbounds.c`): 16-17 -> 8-9 ms. A keyword search's rows from the file whose values nobody asks for lie in one block: 168,000 hits counted 10-15 -> 4.2 ms, joined for the nearest ones 35 -> 18. `colexpr.c` split (`colexpr_run.c`); `tools/probe_mix_scores.py` with ranks, wide terms, 18,000 rows. Gate ok.
- 13:00 UTC (29 Dec) speed: the first searches of a process on a table without a vector index (or where it is no help: `ORDER BY 1 - distance LIMIT 1000`, wide ranges) take all distances from the file on all cores and keep the nearest few thousand rows (new `filenear.c`), instead of row by row or after reading the table into memory: 200,000 x 256, 2 cores: `ORDER BY distance LIMIT 5` 65 -> 33 ms, scores, joins with documents and groups 140-240 -> 35, `WHERE distance < 0.8` 64 -> 34; two searches 195 -> 70, from the third on in memory as before. A selective filter is known from a look at 128 rows and goes the old way. `tools/probe_file_exact.py` drops the index in a third of its rounds; `tools/probe_triggers.py` leaves out scripts whose triggers double a table with every row (SQLite takes minutes, too). Gate ok (once failed on a rest known for long: an UPDATE whose subquery reads the changed table through a view that SQLite makes once).
- 11:39 UTC (29 Dec) fix and speed, searches of a process of its own. Fix: the mixed scores of 09:57 and the related documents of 28 Dec took the rows of an approximate search in the file for all nearest ones (their probes asked for recall 1): exact now, and the probes run at the default target. Speed: exact searches in the stored index go by what its 3-bit codes say for certain about each distance (new `ivf_sure.c`, `ivf_file_sure.c`; the angle between a code and what it stands for is stored, so a distance is known to ± 0.2 |e||w|, where a list's radius says ± |e||w|): 200,000 x 256 with overlapping clusters, `ORDER BY 1 - distance DESC LIMIT 5`, best documents, `row_number()` 180-220 -> 6-9 ms, `WHERE distance < 0.3` 65 -> 8, also with `ORDER BY pos LIMIT`, `BETWEEN` (in memory, too: 46 -> 1.7) and as a condition of IN and EXISTS; approximate searches read the second codes only of rows the first ones leave (6.7 -> 4). Fix (wrong answers, older): in a transaction that had changed a large table still in the file, `… WHERE id >= (SELECT max(id) FROM t)` read the table's old rows, once the subquery had read the table whole. New `tools/probe_file_exact.py` (gate). Gate ok.
- 09:57 UTC (29 Dec) speed: the first rows by a distance and other terms (`ORDER BY vec_distance_cosine(c.v, q) - d.created * 1e-10`, `… * CASE d.lang WHEN 'en' THEN 0.9 ELSE 1 END`, `0.8 * (1 - distance) + 0.2 * boost DESC`), which no index sorts by (new `mixcap.c`): the least and largest values of the other columns and the scores of the nearest rows, which a search finds, bound the distance of the first rows; only those within it get a score. 200,000 vectors of 256 numbers: 11-35 → 3-11 ms in memory, 54-92 → 5-32 in a fresh process (there the rows come from the search in the stored index, more of them until they are enough); 60,000 × 64: as before in memory, 8-17 → 2-12 in a fresh process. `tools/probe_mix_scores.py` (each query again with `+ 0 * random()`).
- 08:48 UTC (29 Dec) speed and memory of subqueries that run once per row: with a WITH table or a recursion of their own (`(WITH RECURSIVE up AS (…) SELECT group_concat(name, '/') FROM up)`, a path per row, failed with "needs more than 1536 MB" from 75,000 rows on) they are bound once now and take no memory per row: 400 → 86 ms for 20,000 paths, a WITH table with one reader 48 → 1.5 (it becomes that reader's subquery, `cteown.c`), recursions are filled again (`cte_again`), VALUES 52 → 14; the steps of any recursion that joins run as they are bound: 200,000 steps 528 → 110 ms. Keyword searches by a text of the outer row in a join (`(SELECT … FROM f JOIN docs d ON … WHERE f MATCH q.text ORDER BY rank LIMIT 1)`) 1.3 → 0.05 ms per row, no memory per row either; so do subqueries that look for rows without a partner. An INSERT … ON CONFLICT DO UPDATE whose subqueries read other tables than its own goes the way for many rows: 50,000 rows 202 → 26 ms, 245 → 27 MB. fix: use after return where EXISTS asks a recursion for its rows one by one; a fresh process said "no such column" for a LEFT JOIN … IS NULL over a large table with a subquery on an outer row in ON. New `tools/probe_with_again.py`; probe_memory.py and probe_fts_shapes.py know searches per row.
- 06:44 UTC (29 Dec) fix (wrong answers of a process that had not read the table yet, large tables): `GROUP BY … HAVING … LIMIT` along an index lost groups or gave none when the first round found too few (since 26 Dec: a second round went on where the first had stopped reading; now every second round starts anew, `cold_unfill`); a FULL JOIN with a condition on the left row lost the rows without a partner (`cold_join.c`); `ORDER BY round(bm25(f), 1), …` over a join ordered by NULL (`joinplan.c`). New `tools/cold_probes.sh` in the gate: forty probes, a process per query, tables of 40 rows counted as large (2.5 minutes); unittests/file/cold_answers.sql. Row order without ORDER BY: `day >= (SELECT max(day) FROM t) - 7` and other bounds with a subquery inside count as bounds of an index, `id IS NOT NULL` in an OR names no table (`jointerms.c`).
- 05:05 UTC (29 Dec) fix (since 25 Dec): a join in a fresh process with a condition on one table through a correlated subquery, `… WHERE (SELECT lang FROM docs d WHERE d.id = c.doc_id) = 'en'`, over more rows than an index finds gave no rows (`cold_join.c` moved the condition into a query of that table alone, where the subquery saw other columns). Found by the new `tools/probe_search_mix.py`: random statements of a search application, each in memory, in a process of its own and with distances that nothing recognises; in the gate (1,500 of them take 20 s), and `--worst 15` lists the slowest forms.
- 04:37 UTC (29 Dec) speed, searches of a process of its own (96,000 chunks × 64, 12,000 documents): keyword searches grouped by document, with subqueries, snippets or a mixed score 60-95 -> 10-30 ms (the fts5 table was read whole for columns nobody asked for); the nearest rows of each of a few groups (`GROUP BY d.lang`, `row_number() OVER (PARTITION BY d.lang …)`, new `groupcap.c`: the distance of the last one needed goes to WHERE) 30-80 -> 15-33, in memory 7 -> 2.5 and 27 -> 3.5; a table is read by all cores, without its vectors if a join leaves them alone, and its first few searches scan (26 -> 3 ms). Reports by partitions, first page (`sum(x) OVER (PARTITION BY cust ORDER BY day) … ORDER BY cust LIMIT 50`, 500,000 rows, new `firstparts.c`) 41-146 -> 0.7-13. `avg()` and `min()` of a distance per group with LIMIT 20 -> 3.6, related documents of a tenant 46 -> 1.6. fix (since 25 Dec): `SELECT doc, min(distance) … WHERE pos = 2 GROUP BY doc ORDER BY 2 NULLS LAST LIMIT 50` in a fresh process without a vector index saw the first rows of the table only; more probes of the gate now ask with a process per query. New `probe_first_pages.py`.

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
2026-12-29 02:20 UTC, reflection 55 (same run, 10 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (9,553 scripts, 0 problems); every method, small_limits.sh,
  arm64.sh; every probe on small thresholds (148 of them; two reports, see below).
- Gains, 96,000 chunks or 500,000 orders: best chunk per document with thresholds and other aggregates (3-9 -> 0.2 ms),
  related documents (195 -> 1.3), semi- and anti-joins (12-60 -> 0.2-2), items of one row beside a large table (28-75 ->
  1-12), WITH tables read several times, searches from the file by a stored row, a distance or several vectors (12-150 ->
  1-4 ms).
- What wasted time: rounds of nearest rows, more each time, for "all within a distance" made wide thresholds slower; one
  search with the distance as its bound from the start, given up when the centroids say there are many, was better at
  once: ask the index the real question instead of a loop around another one. Two gates failed on the probes' own ties
  (4 or 4.0 for both, order of equal ORDER BY keys): such are now left out where the probe makes the data.
- Design: many of the ten were the same step: a query as people write it is turned into one that a fast path knows
  (onerow, subbest, cteown, wherefix). Each such step needs its own probe against the unchanged form, and the affinity
  and collation of what it replaces (four of the bugs found before the gate were these).
- Speed: full benchmarks alternately with 28 Dec (three times each, both orders): nothing slower.
- Next: 1. `tools/probe_slow.py` with new seeds, search forms first; 2. a wrapped run of every probe on small thresholds;
  3. GROUP BY over UNION ALL by parts; 4. an automatic index for `column = constant` once scans have cost as much;
  5. searches from the file where vectors are missing.
