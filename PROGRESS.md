# Progress
Updated: 2026-12-28 06:16 UTC

## Session
Focus: build | since: 2026-12-22 14:57 UTC (role main; the explorer works on exp/ branches)
Proposals: none waiting (exp/index_numbers-idle merged as default 06:10 UTC 25 Dec)
Last run: unfinished: this run is still working (06:16 UTC 28 Dec); everything so far is pushed and passed the gate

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
- 06:16 UTC (28 Dec) fix: `ORDER BY d DESC LIMIT` over a partial index gave the rows upwards after a query that had made an index of our own on d (small tables, since 27 Dec; every probe with a new seed found it); moving sums add only rows that a frame has, and old ones go before new ones come (`1 FOLLOWING AND 1 FOLLOWING`: no overflow, integers stay integers, as SQLite 3.55). speed: a short text is one job for the threads of the text model: one `embed()` 5% sooner, 1.5 → 1.1 ms where four processes share two cores.
- 05:08 UTC (28 Dec) speed: searches with joins in a fresh process: the best hits of a keyword search come from its postings in the file also before a join, and the nearest rows of a table are looked for with what its partners' conditions say of it (coldsets.c): 96,000 × 64, best 10 of 26,000 hits with their texts 56 → 1.4 ms, nearest 10 of one tenant's documents 95 → 2.9, nearest 10 among 13,700 hits 49 → 5.2. Fixed there, found by the new `tools/probe_cold_search.py`: too few rows (since long) and a crash (since 01:45) of `ORDER BY min(distance)` on tables still in the file.
- 04:16 UTC (28 Dec) speed: hybrid scores: a keyword search joined with the table of its texts (and that one's documents) is one query on that table, bm25() a value per row, put together with distances in blocks (new ftshits.c, starjoin.c): `ORDER BY 0.7 * distance + 0.02 * bm25(f) LIMIT 10` over 26,000 hits 9.4 → 1.7 ms, scores summed per document 8.3 → 1.4, with `snippet()` 10.5 → 2.2. `rank` compares like SQLite's NUMERIC column (`rank < '-0.5'` was true for all). New `tools/probe_keyword_star.py`; `tools/few_rows.sh --probes` runs every probe on a build with small thresholds (6 min).
- 03:08 UTC (28 Dec) fix: `WHERE NOT (b <> 5) ORDER BY b DESC, id` gave the ids downwards on small tables with an index on b (since 02:37; a walk that SQLite makes backwards was taken for sorted). Found by all probes against a build with small thresholds, which now runs before a change is pushed; 110 of them ok with two new seeds.
- 02:36 UTC (28 Dec) fix: `GROUP BY … ORDER BY min(round(distance, 1)) LIMIT` over a join lost the groups without any vector when more rows had none than the search took (since 01:45, found by `probe_search_joins` with a new seed; jointopk.c `drop_last`). Rows without ORDER BY come in SQLite's order again where a condition has fixed parts (`NOT (a >= 0)`, `5 IS NULL OR a < 5`; since 27 Dec): small tables are planned by WHERE as it was written, less what SQLite's own parser takes away (jointerms.c `jc_parsed`). New `tools/probe_errors.py` (errors in single rows, hidden or raised wrongly).
- 01:45 UTC (28 Dec) speed: the best chunk of each document (`GROUP BY … ORDER BY min(distance) LIMIT`) stays a nearest-rows search although some rows have no vector (2.7 → 0.22 ms, joined 10.9 → 0.20), the first row of each partition by column copies (11 → 4.5 ms), windows over joins with parent tables (14 → 3.5), scores per document by subqueries (24 → 6). Fixed, found by new seeds: `+name` in the first core of a UNION ALL lost its collation; `ORDER BY b LIMIT 5` hid an error (malformed JSON, vectors of other sizes) in rows it never looked at. New `tools/probe_vec_groups.py`.
- 00:39 UTC (28 Dec) cosine bounds by angles, not distances: exact and approximate searches near their rows read fewer lists (per search: top 1 26.6 → 12.7 µs, exact top 5 38 → 25); nearest rows among `x IN (SELECT …)`: a constant set is listed once per statement, a long one not looked up, no second test of rows found (per outer row 1.16 → 0.15 ms, 0.35 → 0.08; once 1.2 → 0.6)
- 23:22 UTC (27 Dec) joins of chunks with their documents as a search or a score on the chunks alone, also per outer row (starjoin.c `star_near`: time-decay score 16 → 2.3 ms, `d.tenant IN (…)` per row 0.6 → 0.2 ms); the loops' costs ask the vector index what a distance cap reads and count all equalities (joinown.c; 600 random statements 6.9 → 4.1 s); a kept plan is made again after 16 runs; distance caps before long `IN (SELECT …)` lists (8.7 → 1.9 ms)
- 19:27 UTC (27 Dec) an index on a filter's column no longer slows searches down: a range that keeps many rows goes by the vectors' lists, the condition tested on copies of its columns (960,000 rows, `day >= x`: 30-140 -> 0.25-0.6 ms; `count(*)` under a distance 10 -> 0.25); distances as values are worked out for whole blocks on all cores (`avg(distance)` 9 -> 2.4 ms, `ORDER BY 0.7 * d1 + 0.3 * d2` 12 -> 3.1, `(1 - d) * exp(-age)` 11.6 -> 1.7); EXISTS under a distance tries some rows first (15 -> 3 ms), as a list in joins 251 -> 1.6; MATCH tested row by row marks its rows. Fixed: a crash where statements side by side work with more than 8 expressions of a table (its copy was put out meanwhile), `WHERE CAST(x AS TEXT)`, which of equal rows come (small LIMITs, partial indexes, lookups per row: 0.8 -> 0.1% unlike SQLite). New: tools/random_search.py, probe_tie_rows, probe_vec_ranges, probe_vec_values
- 14:57 UTC (27 Dec) searches over joins ask first whether the join by its keys finds its few rows sooner than joining the nearest ones (within a document 0.9-3.4 -> 0.05 ms; `(SELECT min(distance) … WHERE f.q = q.id)` per row 3.3 ms -> 4 us); lists that depend on the row around (`c.id IN (SELECT … WHERE f.q = q.id)`) lead to the rows by key (> 10 s -> 8 ms); joins of 3-5 tables by a key they share come in SQLite's order of rows (88.4 -> 99.9% of 2,549 random joins; `a.k = c.k` derived, SQLite's cost model fitted to 10,000 of its plans), four tables 100 -> 0.06 ms; window keys of few different texts by a dictionary (118 -> 90 ms); tools/probe_row_lists.py, probe_join_keys.py in the gate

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
