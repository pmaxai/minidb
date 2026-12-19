# Progress
Updated: 2026-12-19 07:12 UTC

## Session
Focus: build | since: 2026-12-18 16:51 UTC | next: explore from 2026-12-19 16:51 UTC
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | full run 2432/2432 | checking build: no errors
(No public tests for stages 7–10. Stage 7 works for both models against
numpy references; stage 8: window functions (ranking + value), fts5
tables, MATCH, t('q'), bm25/rank, highlight, posting index; stage 9:
codes, positions, hints, schema, --describe; stage 10: in-memory branches.)
Benchmarks (quick, 2026-12-19 07:00 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.10GHz, AVX-512; ±20% noise, compare only within one run):
vec_exact 0.037 s (5 q) | vec_index_query 0.120 s (30 q, recall 1.0,
flat) | vec_filter50 0.040 s | vec_filter1 0.013 s | embed_query minilm
4 ms | embed_docs minilm 5.8 s, potion 0.013 s | keyword 0.044 s | hybrid
0.270 s | load_rows 0.244 s | pk_lookup 0.035 s | join3 0.019 s.

## Current task
Stage 8 FTS5 in steps (docs/FTS.md): (a)–(f) done (tokenizers, tables,
MATCH, bm25/rank, highlight, posting index). Next: top-k (block-max)
for `MATCH … ORDER BY rank LIMIT k`, then (g) hybrid CTE plan.
Branches in files are done (2026-12-19 07:03).

## Done (latest 10, newest first)
- Stage 10 branches in database files (store.c, branch.c, pager.c): the
  meta root is a branch list tree (name, parent, catalog root); open loads
  every branch (rows of a tree shared by root; old single-catalog files
  still open); CREATE/DROP BRANCH commit the list (a new branch reuses
  the source's trees); pages a branch wrote after its last fork are freed
  eagerly (pager_set_owner), others wait for the sweep (open, DROP
  BRANCH). tools/probe_branch_file.py (file in split sessions = memory,
  1400 cases). 100 branches of 50 MB: +0 bytes; kill -9 on a branch: all
  printed commits present. Speed step: quick bench before/after within
  noise (2 cores Xeon @ 2.10GHz), no change made.
- Window functions percent_rank(), cume_dist(), ntile(n), lag/lead,
  first_value/last_value/nth_value (default frame: partition start to
  the last peer), aggregates inside their arguments (select.c
  window_finish per partition, win_value); tools/probe_window_value.py
  1500 + 400 random queries equal to sqlite3; window_ntile.sql,
  window_value.sql. Named windows: `WINDOW w AS (…)` + `OVER w`
  (copied in at bind); window_named.sql equal to sqlite3.
- fts5 table-valued form `t('query')` = t with `t MATCH 'query'` (WHERE,
  or ON of a LEFT JOIN; aliases, correlated arguments, bm25/rank); `t()`
  = t (scan.c fts_table_call). unittests/sql/fts_table_call.sql (equal
  to sqlite3).
- Aggregate ORDER BY (`group_concat(x, sep ORDER BY y DESC, …)`, SQLite
  3.44+) for sum/total/avg/group_concat (count/min/max ignore it);
  DISTINCT keeps the first row of a value in input order, then sorts (as
  SQLite); `string_agg(x, sep)`; scalar/window calls refuse ORDER BY.
  Aggregate argument counts checked at bind as SQLite (`sum(a, b)`,
  `count(a, b)`, DISTINCT with 2 args were accepted); aggregate_args.sql.
  tools/probe_aggorder.py: 1700 random queries equal to sqlite3;
  unittests/sql/aggregate_order.sql.
- UNION/INTERSECT/EXCEPT rows in ascending order of all columns, as
  SQLite's (compound.c); tools/probe_compound.py: 175/313 differed, now 0.
- Affinity as SQLite for FROM-subquery / CTE / VALUES result columns
  and scalar / `IN (SELECT …)` subqueries (Column.no_aff, RowSink.aff);
  probe_autoindex.py ~25% wrong on TEXT joins, now 0.
- Speed step: automatic index for joins on CTE/subquery temp tables
  (access.c auto_index_add, from 16 rows; only when the comparison
  converts no stored value): quick hybrid 0.72 → 0.23 s.
- Stage 8 step (f): area `text_index`, method `postings` (default;
  fts_index.c): term → ascending row positions built on first use per
  Table.version; `t MATCH const` narrows the scan to candidates (exact
  test still runs); bm25 statistics from the postings. `scan` kept.
  Quick keyword 1.00 → 0.045 s, hybrid 0.90 → 0.72 s. fts_matchdiff
  identical to scan; unittests/sql/fts_index.sql.
- Stage 8 steps (d)+(e): `bm25(t [, weights])`, hidden `rank` column
  (`ORDER BY rank`), `highlight(t, col, open, close)` with SQLite's
  scores/texts (fts_match.c). fts_matchdiff --bm25: 3000 queries × 3
  tokenizer specs, 4 differ (NOT quirks, docs/FTS.md). Speed step:
  unicode61 ASCII fast path, keyword 1.50 → 1.08 s.
- Stage 8 steps (b)+(c): `CREATE VIRTUAL TABLE t USING fts5(…)` (fts.c,
  stored in files as the CREATE text); `WHERE t MATCH 'q'` with the full
  query syntax (fts_query.c, fts_match.c); tools/fts_matchdiff.py.
## Next (at most 10)
00. Which of two equal values (1 vs 1.0) a UNION keeps is not always
   SQLite's (minidb keeps the first). FROM-subquery columns of a compound
   have no affinity here (newer SQLite combines the arms' affinities).
0. Branches in files: every branch is loaded at open (memory = one copy
   of the rows + a pointer array per branch table); lazy loading on first
   USE would cut open time with many changed branches. The branch list
   is rewritten (one page) at every commit.
1. Stage 8: top-k for MATCH … ORDER BY rank LIMIT k (Current task);
   two MATCH terms on one table (`WHERE t MATCH 'lost' AND t MATCH
   'parcel'`): SQLite ANDs them into one query for bm25/rank/highlight
   (bm25 -2e-06 per row, highlight marks both words); minidb scores only
   the last bound MATCH (Source.match; bind.c bind_match) — chain them; planner
   recognising indexed searches in CTEs; aggregates OVER (…), `OVER (w
   ORDER BY …)` and explicit frames (ROWS/RANGE …) are not supported.
2. embed speed: full embed_docs_minilm ≈ 2000 texts, limit 5 × 60 s
   (bench.py d_part). Next: int8 weights with AVX-512 VNNI, more helper
   threads when nproc > 2, f32 layernorm (softmax exp tried: no gain).
3. Lookups: IN (SELECT …) lookups; IN lists in join levels (access.c).
   INSERT OR REPLACE and explicit smaller
   rowids leave rows out of rowid order, so scans (group_concat without
   ORDER BY) differ from SQLite. UPDATE … SET id = id + 1000 WHERE a > 0
   (index on a): SQLite updates in index order and can hit a UNIQUE
   error midway; minidb checks rows in table order and succeeds.
4. Joins: hash join when the inner level has no index (temp tables get
   automatic indexes now); ORDER BY/LIMIT through an index.
5. Stage 9 leftovers: minidb_schema/--describe list tables by name, not
   creation order; UNIQUE constraints are not listed as indexes; no test
   script for --describe yet.
6. Exact search: stored norms, contiguous vector block (query norm once
   tried: no clear gain).
7. Tokenizer gaps: added tokens written in the text ("[CLS]") are not
   matched as specials; no canonical reordering after NFD; model2vec's
   median-length text cut is unverified for very long texts.
8. Stage 5 leftovers: partial (WHERE) and expression indexes.
9. Errors in subqueries that never run (e.g. `… WHERE id IN (SELECT
   bad_col FROM b)` over an empty table) are not reported: subqueries
   bind when first run. RETURNING, UPDATE … FROM (not in SPEC).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
2026-12-19 06:22 UTC, reflection 10 (11 commits after reflection 9).
- Deep checks: full checking run 2432/2432; fuzzer 540 s: 15475 runs × 40
  statements, 0 problem inputs.
- Gains: SQL breadth checked by a sqlite3 probe per feature (aggregate
  ORDER BY, string_agg, argument counts, t('q'), 8 window functions,
  named windows: ~4000 random queries, 0 differences). Waste: two speed
  steps without gains (keys-first top-k, -O3): timing noise (±20%) hides
  changes under ~10%, and the flat scan is bound by bytes, not
  instructions.
- Recurring: none failing. Probes keep finding real gaps (sum(a, b) was
  accepted silently): every new function gets a bind-time argument check.
- Design vs speed goals: vector search is still a flat scan over row
  blocks; quick numbers cannot show small wins. Next speed work must cut
  bytes (contiguous f32/f16 block, IVF) and be measured with many queries
  (200-query script, medians of 5), not the 30-query quick bench.
- perf/results.csv: no drift (2.10 and 2.30 GHz machines alternate).
- Plan for the next 10 iterations:
  1. Branches in files (STORAGE.md plan), started at the start of a run.
  2. Keyword top-k: block-max / WAND over postings for ORDER BY rank LIMIT.
  3. Exploration session (16:51): vector_index ivf, contiguous vector block.
  4. Aggregates OVER (…) and explicit frames; `OVER (w ORDER BY …)`.
  5. Stage 9: minidb_schema in creation order (needs a stored sequence).
