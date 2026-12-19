# Progress
Updated: 2026-12-19 11:17 UTC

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
Benchmarks (quick, 2026-12-19 11:14 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512; ±20% noise, compare only within one run):
vec_exact 0.023 s (5 q) | vec_index_query 0.101 s (30 q, recall 1.0,
flat) | vec_filter50 0.033 s | vec_filter1 0.011 s | embed_query minilm
4 ms | embed_docs minilm 5.4 s, potion 0.007 s | keyword 0.034 s | hybrid
0.173 s | load_rows 0.143 s | pk_lookup 0.014 s | join3 0.016 s.

## Current task
Stage 8 FTS5 in steps (docs/FTS.md): (a)–(f) done (tokenizers, tables,
MATCH, bm25/rank, highlight, posting index). Next: top-k (block-max)
for `MATCH … ORDER BY rank LIMIT k`, then (g) hybrid CTE plan
(tools/hybrid_parts.py shows where hybrid time goes). Reflection 11 done
(2026-12-19 11:00); the next one is due after 10 more commits.

## Done (latest 10, newest first)
- minidb_schema and --describe list tables in creation order (Table.seq,
  kept by clones/branches/renames; the catalog record is written by seq
  so files keep it). --describe compares lists in order (tests/run.py
  subset), so a two-table describe test depended on it.
- Subqueries that never run (empty tables, LIMIT 0, CASE not taken,
  UPDATE/DELETE matching nothing, sink stopped early) report their
  binding errors as SQLite does at prepare: after a query runs,
  check_unrun (select.c) dry-runs each subquery not yet run (Db.dry:
  scans yield no rows, no implicit aggregate row, CTE results and
  subquery caches not kept); `x AND 0` skipped (SQLite folds it).
  tools/probe_unrun.py: 4800 random statements equal to sqlite3 (was ~4%
  wrong); unittests/sql/subquery_unrun.sql.
- Two MATCH terms on one fts5 table (`t MATCH 'a' AND t MATCH 'b'`):
  bm25/rank/highlight use their AND, as SQLite (FtsMatchCache.and_prev,
  fts_match.c aux_query); 240 random queries equal to sqlite3;
  unittests/sql/fts_two_match.sql.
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
## Next (at most 10)
1. Stage 8: top-k for MATCH … ORDER BY rank LIMIT k (Current task);
   `col MATCH 'x' AND t MATCH 'y'` (different column filters) still
   scores only the last MATCH; aggregates OVER (…), `OVER (w ORDER BY …)`
   and explicit frames (ROWS/RANGE …) are not supported (not in SPEC).
2. embed speed: full embed_docs_minilm ≈ 2000 texts, limit 5 × 60 s
   (bench.py d_part). Next: int8 weights with AVX-512 VNNI, more helper
   threads when nproc > 2, f32 layernorm (softmax exp tried: no gain).
3. Lookups: IN (SELECT …) lookups; IN lists in join levels (access.c).
   INSERT OR REPLACE and explicit smaller rowids leave rows out of rowid
   order, so scans (group_concat without ORDER BY) differ from SQLite.
   UPDATE … SET id = id + 1000 WHERE a > 0 (index on a): SQLite updates
   in index order and can hit a UNIQUE error midway; minidb succeeds.
4. Joins: hash join when the inner level has no index (temp tables get
   automatic indexes now); ORDER BY/LIMIT through an index. EXPLAIN
   QUERY PLAN is a syntax_error (SPEC "Speed" mentions it for checking
   plans and methods): rows like SQLite's (SCAN/SEARCH t USING …).
5. Stage 9 leftovers: --describe and minidb_schema list a table's
   indexes as unique keys, then plain, then vector indexes (not creation
   order; tests compare lists in order; USAGE documents it). Plan (~45
   min): a creation seq on TableKey and on vector indexes (global counter
   like table_seq, kept by clones), written into the catalog record with
   old files still readable, and both lists merged by seq in schema.c; UNIQUE constraints are not listed as indexes; an
   index row follows its table in minidb_schema; no --describe test script. `x AND 0`: SQLite skips names below it at
   prepare; minidb runs the left side first (error if it is bad).
6. Exact search: stored norms, contiguous vector block (query norm once
   tried: no clear gain).
7. Tokenizer gaps: added tokens written in the text ("[CLS]") are not
   matched as specials; no canonical reordering after NFD; model2vec's
   median-length text cut is unverified for very long texts.
8. Stage 5 leftovers: partial (WHERE) and expression indexes. RETURNING,
   UPDATE … FROM (not in SPEC).
9. Compounds: which of two equal values (1 vs 1.0) a UNION keeps is not
   always SQLite's; FROM-subquery columns of a compound have no affinity.
10. Branches in files: every branch is loaded at open; lazy loading on
   first USE would cut open time with many changed branches.

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
2026-12-19 10:58 UTC, reflection 11 (11 commits after reflection 10).
- Deep checks: full checking run 2432/2432; fuzzer 600 s: 16113 runs × 40
  statements, 0 problem inputs (150 s more after the fixes: 3727, 0).
- Gains: stage 10 finished (branches in files; eager page freeing: 2000
  commits on a branch 25.1 → 1.0 MB); two-MATCH bm25 as SQLite. The
  sqlite3 probe written in this reflection (probe_unrun.py) found that
  subqueries that never ran skipped their binding errors (~4% of random
  statements): fixed. Waste: the Expr-layout speed step (noise only).
- Recurring: none failing. Design gap behind the last find: binding is
  lazy (first run) instead of a prepare pass; the dry run patches it. A
  real prepare/plan pass would also be where IVF and top-k get chosen.
- Design vs speed goals: vector search is still a flat scan over row
  blocks (full bench: 200k × 384 f32 = 300 MB per query); hybrid's
  vector half is the same scan. Keyword top-k still scores every hit.
- perf/results.csv: no drift on either machine (2.30 GHz: vec_exact
  0.026–0.049 s, load_rows 0.143–0.155 s; 2.10 GHz similar).
- Most informative idea next: IVF + contiguous vector block (explore).
- Plan for the next 10 iterations:
  1. Keyword top-k (block-max over postings) for ORDER BY rank LIMIT k.
  2. Exploration from 16:51: vector_index ivf, contiguous f32 block,
     f16/int8 scan + exact re-rank; measure with 200-query scripts.
  3. Stage 9/10 probes: error positions and hints inside subqueries,
     CTEs and triggers of errors in branches (USE in a transaction …).
  4. --describe test script; minidb_schema in creation order.
  5. Hash join for unindexed inner levels; IN (SELECT …) lookups.
