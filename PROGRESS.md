# Progress
Updated: 2026-12-19 06:09 UTC

## Session
Focus: build | since: 2026-12-18 16:51 UTC | next: explore from 2026-12-19 16:51 UTC
Experiment in progress: none
Last run: unfinished: run in progress (05:48 UTC)

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | full run 2432/2432 | checking build: no errors
(No public tests for stages 7–10. Stage 7 works for both models against
numpy references; stage 8: window functions, fts5 tables, MATCH,
bm25/rank, highlight, posting index; stage 9: codes,
positions, hints, schema, --describe; stage 10: in-memory branches.)
Benchmarks (quick, 2026-12-19 04:59 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.10GHz, AVX-512; noisy, compare only within one run):
vec_exact 0.030 s (5 q; mostly first-query warm-up) | vec_index_query
0.116 s (30 q, recall 1.0, flat) | vec_filter50 0.040 s | vec_filter1
0.013 s | embed_query minilm 5 ms, potion <1 ms | embed_docs minilm
5.4 s, potion 0.010 s (200 texts) | keyword 0.046 s | hybrid 0.224 s |
open_query 0.020 s | open_embed 0.035 s | load_rows 0.195 s | pk_lookup
0.019 s | index_lookup 0.043 s | range 0.033 s | join3 0.020 s |
group_by 0.027 s | single_inserts 0.093 s.

## Current task
Stage 8 FTS5 in steps (docs/FTS.md): (a)–(f) done (tokenizers, tables,
MATCH, bm25/rank, highlight, posting index). Next: top-k (block-max)
for `MATCH … ORDER BY rank LIMIT k`, then (g) hybrid CTE plan.
Branches in files (Next 0) need more than one run; start them at the
beginning of a run.

## Done (latest 10, newest first)
- Window functions percent_rank(), cume_dist(), ntile(n), lag/lead,
  first_value/last_value/nth_value (default frame: partition start to
  the last peer), aggregates inside their arguments (select.c
  window_finish per partition, win_value); tools/probe_window_value.py
  1500 + 400 random queries equal to sqlite3; window_ntile.sql,
  window_value.sql.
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
  (column refs keep theirs, CASTs theirs, other expressions none:
  Column.no_aff, RowSink.aff) and scalar `(SELECT col …)` (eval.c);
  tools/probe_autoindex.py was ~25% wrong on TEXT joins, now 0;
  unittests/sql/subquery_affinity.sql, scalar_subquery_affinity.sql.
  Scalar and `IN (SELECT …)` subqueries take the affinity of the first
  result column as run (SELECT *, nested, rightmost compound core: SQLite
  3.53 checked); unittests/sql/in_subquery_affinity.sql.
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
- Speed step after IN lookups: distance method avx2_f32b (f32 blocks of
  32 summed in f64) is the default: vec_exact 0.045 → 0.036 s,
  vec_index_query 0.267 → 0.211 s. avx512_f32b kept, no gain.

## Next (at most 10)
00. Which of two equal values (1 vs 1.0) a UNION keeps is not always
   SQLite's (minidb keeps the first). FROM-subquery columns of a compound
   have no affinity here (newer SQLite combines the arms' affinities).
0. Stage 10 branches in files: follow the plan in docs/STORAGE.md
   "Branches" (branch tree under the meta root; no eager page frees
   while 2+ branches exist, sweep at open and DROP BRANCH; load a branch
   on first USE, share rows by tree root; snaps/cat_root per branch).
   Then remove the internal_error in branch_create. Test: 100 branches
   of 50 MB grow the file < 5 MB; kill -9 on a branch; reopen + --branch.
1. Stage 8: top-k for MATCH … ORDER BY rank LIMIT k (Current task);
   bm25 with two MATCH terms on one table (SQLite ANDs them); planner
   recognising indexed searches in CTEs; WINDOW w AS (…), aggregates
   OVER (…) and explicit frames (ROWS/RANGE …) are not supported.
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
2026-12-19 05:10 UTC, reflection 9 (28 commits after reflection 8, many
of them docs/progress).
- Deep checks: full checking run 2432/2432; fuzzer 540 s (corpus incl.
  the new fts_index / affinity SQL files): 13192 runs × 40 statements,
  0 crashes, sanitizer reports or timeouts.
- Biggest gains: FTS5 complete for SPEC (tables, MATCH, bm25/rank,
  highlight) with random diffs against SQLite at every step; the posting
  index (keyword 1.0 → 0.045 s) and automatic indexes on temp tables
  (hybrid 0.9 → 0.23 s). Random probes against sqlite3 keep finding real
  gaps outside the public tests (temp-column affinity, UNION order):
  write a probe for every area touched. Waste: little; one false start
  measuring hybrid with a binary that could not find the models.
- Recurring: none failing. Design gap found: temp tables had no SQLite
  column affinity; now carried by RowSink.aff (compounds still none).
- Design vs later stages: keyword search now scans candidates per query;
  `ORDER BY rank LIMIT k` still scores every candidate (fine at 20k docs,
  the full bench has 200k). Branches in files are the largest open SPEC
  item (stage 10); vector search is still a flat scan (no IVF/HNSW).
- perf/results.csv: no drift on the 2.10 GHz machine; vec_* within noise.
- Most informative idea next: IVF in the exploration session (16:51), and
  a contiguous vector block per column.
- Plan for the next 10 iterations:
  1. Branches in files (STORAGE.md plan), started at the start of a run.
  2. Keyword top-k: block-max / WAND over postings for ORDER BY rank LIMIT.
  3. Hybrid: check the full-size hybrid bench (200k docs) for hot spots.
  4. Exploration session: vector_index ivf (then hnsw), int8 BERT.
  5. Aggregate ORDER BY (`group_concat(x ORDER BY y)`); more sqlite3
     probes (window and GROUP BY probes: equal).
