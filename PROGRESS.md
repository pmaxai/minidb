# Progress
Updated: 2026-12-18 22:45 UTC

## Session
Focus: build | since: 2026-12-18 16:51 UTC | next: explore from 2026-12-19 16:51 UTC
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | full run 2432/2432 | checking build: no errors
(No public tests for stages 7–10. Stage 7 works for both models against
numpy references; stage 9 codes/positions/name hints work.)
Benchmarks (quick, 2026-12-18 22:15 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.10GHz, AVX-512 capable): vec_exact 0.026 s (5 q) |
vec_index_query 0.120 s (30 q, recall 1.0, flat) | vec_filter50 0.039 s |
vec_filter1 0.011 s | embed_query minilm 4 ms, potion <1 ms | embed_docs
minilm 7.8 s, potion 0.009 s (200 texts) | open_query 0.019 s | open_embed
0.077 s | load_rows 0.149 s | pk_lookup 10.2 s (0.014 s after rowid lookups) | index_lookup 9.1 s (0.040 s after column indexes) | range
0.40 s (0.04 s with index ranges + ORDER BY early stop) | join3 timeout (>60 s) → 0.020 s with index joins | group_by 0.032 s | single_inserts
0.105 s | keyword/hybrid: stage 8.
First baseline (perf/results.csv): vec_exact 5.04 s.

## Current task
none (stage 7 complete as far as SPEC goes; see Next).

## Done (latest 10, newest first)
- ORDER BY … LIMIT on one table stops after offset+limit rows when the
  scan already yields ORDER BY order (index columns then rowid, or rowid
  order; an unnarrowed scan switches to an index on the first term);
  quick range 0.45 → 0.04 s; ORDER BY probe (2203 statements) keys equal.
- Range terms (BETWEEN, <, <=, >, >=, flipped) on the rowid / INTEGER
  PRIMARY KEY or an indexed column narrow one-table scans (colidx_range,
  colidx_rowid_span); rowid misses use the cached order check. quick
  range 0.59 → 0.45 s; randomized probe vs SQLite (1002 statements) equal.
- Index nested-loop joins (access.c): per level a rowid/INTEGER PRIMARY
  KEY or column-index lookup keyed by an ON term (or WHERE term unless
  LEFT JOIN) over earlier levels; level 0 narrows by WHERE rowid ranges;
  rowid order cached per Table.version. join3 >60 s → 0.020 s (quick);
  randomized probe vs SQLite (294 statements) equal.
- Speed: a constant text vector argument (vec_distance_cosine(emb,
  '[…]') without vector()) was parsed per row; now once per statement
  (20 queries over 20k×384: 19.6 → 0.12 s). unittests/sql/vec_text_arg.sql.
- WHERE indexed_col = constant: column index (colindex.c) = row positions
  sorted by the index's columns then rowid, built when wanted twice at
  one Table.version (table_touch at every row change), SQLite comparison
  affinity on the constant; quick index_lookup 16.6 s → 0.040 s.
  unittests/sql/index_lookup.sql.
- WHERE rowid/INTEGER PRIMARY KEY = integer constant: binary search; a
  hit is the row (rowids are unique), a miss is trusted only if the rows
  are in rowid order (O(n) check), else full scan; pk_lookup 9.4 s →
  0.014 s. unittests/sql/rowid_lookup.sql.
- NATURAL [LEFT] JOIN (USING all common columns; NATURAL no longer read
  as an alias). unittests/sql/natural_join.sql.
- Stage 9 name hints: unknown table/column/function → "did you mean 'x'?"
  (≤ 2 edits) + valid names (tables incl. CTEs and system tables, join
  columns deduplicated). unittests/sql/name_hints.sql.
- BERT encoder (transformer kind; minilm works as default): matches a
  numpy forward pass (tools/bertref.py, min cosine 1.0000000); speed:
  4×2 blocked AVX2 matmul, AVX2 attention, helper thread for big
  products (embed methods bert_f32 / bert_f32_1thread); 18.4 → 8.0 s.
- Generated columns (STORED/VIRTUAL, any expression), generated_column
  error, ADD/RENAME/DROP COLUMN as SQLite; embed() columns record model
  name (default written in) + fingerprint → model_changed on writes.

## Next (at most 10)
0. URGENT (score): full embed_docs_minilm = 2000 texts × ~46 ms ≈ 92 s >
   bench MEASURE_LIMIT 60 s → scores 0. Embed the rows of one INSERT on
   both cores (one text per thread; bert scratch per thread), fast
   erf/exp (17% of instructions), then int8 weights with AVX-512 VNNI.
1. Lookups: UPDATE/DELETE (match_rows) do not use rowid/column indexes yet; IN
   (list) lookups. INSERT OR REPLACE
   and explicit smaller rowids leave rows out of rowid order, so scans
   (group_concat without ORDER BY) differ from SQLite.
2. Joins: hash join when the inner level has no index; ORDER BY/LIMIT
   through an index; IN (list) lookups.
3. Stage 9: minidb_schema, --describe (models, generated columns,
   vector index metric/method).
4. Stage 8: window functions; FTS5 (unicode61, trigram), MATCH, bm25,
   highlight; planner recognising indexed searches in CTEs.
5. embed speed: AVX-512 matmul, attention on the helper thread, batch the
   rows of one INSERT, fast erff/expf, no f32 copy of F32 weights.
6. Exact search: query norm once, stored norms, contiguous vector block.
7. Tokenizer gaps: added tokens written in the text ("[CLS]") are not
   matched as specials; no canonical reordering after NFD; model2vec's
   median-length text cut is unverified for very long texts.
8. Stage 5 leftovers: partial (WHERE) and expression indexes.
9. RETURNING, UPDATE … FROM (SQLite features agents use; not in SPEC).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
2026-12-18 22:02 UTC, reflection 5 (16 commits after reflection 4).
- Deep checks: full checking run 2432/2432, 0 reports; fuzzer 480 s
  (31015 runs × 40 statements, now with stage 7 snippets): 0 problems;
  SQL regression files and unit tests pass in ASan. (A first fuzz run
  died after 3 min because minidb-check was rebuilt under it.)
- Biggest gains: the first benchmark run. It showed vec_exact at 1 s per
  query because vector('…') was parsed for every row; caching constant
  calls (5.19 → 0.076 s), AVX2 distances, top-k heap and dropping the
  per-call aggregate check brought it to 0.027 s. Stage 7 went from
  nothing to working embed() for both models, checked against numpy
  references written in tools/. Waste: none notable; measuring with
  `--only` per group keeps each check under a minute.
- Recurring: none new. Visit-order SQLite behaviours remain the known
  class (probe against Python sqlite3).
- Design vs later stages: stage 8 needs window functions, FTS5 virtual
  tables and a planner that recognises indexed searches inside CTEs;
  the Collector/top-k path is the place for "ORDER BY rank LIMIT k".
  The tokenizer interface (tokenizer.h) is ready for BPE/Unigram kinds.
  pk_lookup (11 s) and join3 (timeout) show the missing planner: no
  index or rowid access paths at all yet.
- perf/results.csv has one full quick run (baseline); no trend yet.
- Most informative idea next: a real vector index (IVF or HNSW) in an
  exploration session; for build sessions, rowid/index lookups.
- Plan for the next 10 iterations:
  1. Rowid lookups (WHERE ipk = …) and equality lookups via CREATE INDEX.
  2. Index nested-loop join on equality (join3), then GROUP BY speed.
  3. Stage 9: minidb_schema, --describe (models, generated columns).
  4. Stage 8: window functions row_number/rank/dense_rank.
  5. Stage 8: FTS5 (unicode61, trigram), MATCH, bm25, highlight.
