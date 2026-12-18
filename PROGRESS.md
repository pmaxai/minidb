# Progress
Updated: 2026-12-18 23:40 UTC

## Session
Focus: build | since: 2026-12-18 16:51 UTC | next: explore from 2026-12-19 16:51 UTC
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | full run 2432/2432 | checking build: no errors
(No public tests for stages 7–10. Stage 7 works for both models against
numpy references; stage 9 codes/positions/name hints work.)
Benchmarks (quick, 2026-12-18 23:45 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512; noisy, compare only within one run):
vec_exact 0.049 s (5 q) | vec_index_query 0.262 s (30 q, recall 1.0,
flat) | vec_filter50 0.084 s | vec_filter1 0.014 s | embed_query minilm
5 ms, potion <1 ms | embed_docs minilm 5.73 s, potion 0.009 s (200
texts) | open_query 0.017 s | open_embed 0.080 s | load_rows 0.155 s |
pk_lookup 0.028 s | index_lookup 0.035 s | range 0.034 s | join3 0.013 s
| group_by 0.020 s | single_inserts 0.117 s | keyword/hybrid: stage 8.
First baseline (perf/results.csv): vec_exact 5.04 s.

## Current task
none (just done: window functions; next: FTS5 in a later run).

## Done (latest 10, newest first)
- Stage 8: window functions row_number(), rank(), dense_rank() OVER
  ([PARTITION BY …] [ORDER BY …]) in result columns and ORDER BY, also
  over GROUP BY groups (aggregates inside OVER; select.c window_finish); windows done last to first as stable sorts, output
  in the first window's order, as SQLite. unittests/sql/window.sql.
- Speed step: vector values in the file codec are one memcpy on
  little-endian hosts (open of 20k×384: 28 → 23 ms). Quick bench at
  23:45 (2 cores, Xeon @ 2.30GHz): vec_exact 0.049, vec_index_query
  0.262, embed_docs_minilm 5.73 s, others as in Status.
- Stage 9: ./minidb --describe PATH: one JSON line (branch "main",
  branches, models, tables by name with rows, columns {name, type,
  notnull, default (SQL text), pk, generated, model}, indexes {name,
  columns, unique, vector/metric/method}). schema.c.
- Stage 9: minidb_schema (type, name, table_name, sql; tables by name,
  each followed by its unique/plain/vector indexes; sql rebuilt from the
  catalog so ALTER shows). unittests/sql/minidb_schema.sql.
- Speed step: fast AVX2 GELU (erf by Abramowitz–Stegun 7.1.26 with a
  polynomial exp; max |diff| 1.2e-7 vs erff); 100 texts 3.24 → 2.80 s
  (medians of 3); old one kept as MINIDB_EMBED=bert_f32_erff.
- embed batch: before the generated-column loop of INSERT/UPDATE, the
  embed() calls (constant model) of all rows are tokenized and run one
  text per thread (bert_embed_many; cons_embed_prefetch → embed_prefetch,
  cache cleared at statement end). quick embed_docs_minilm medians 7.15
  → 6.60 s. unittests/sql/embed_batch.sql.
- t.x with t twice in FROM (no aliases) → ambiguous_column, unless USING
  merged x (fuzzer find). unittests/sql/ambiguous_self_join.sql.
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

## Next (at most 10)
0. embed speed (search score): full embed_docs_minilm ≈ 2000 texts; its
   limit is 5 × MEASURE_LIMIT = 300 s (bench.py d_part), not 60 s. Rows
   of one INSERT now run on both cores, GELU is vectorized; next a
   vectorized softmax exp in attention, f32 layernorm, then int8
   weights with AVX-512 VNNI.
1. Lookups: UPDATE/DELETE (match_rows) do not use rowid/column indexes yet; IN
   (list) lookups. INSERT OR REPLACE
   and explicit smaller rowids leave rows out of rowid order, so scans
   (group_concat without ORDER BY) differ from SQLite.
2. Joins: hash join when the inner level has no index; ORDER BY/LIMIT
   through an index; IN (list) lookups.
3. Stage 9 leftovers: minidb_schema/--describe list tables by name, not
   creation order; UNIQUE constraints are not listed as indexes; no test
   script for --describe yet.
4. Stage 8: FTS5 (unicode61, trigram), MATCH, bm25, highlight; planner
   recognising indexed searches in CTEs; WINDOW w AS (…), ntile, other
   window functions and frames are not supported.
5. embed speed: AVX-512 matmul, attention on the helper thread, batch the
   rows of one INSERT, fast erff/expf, no f32 copy of F32 weights.
6. Exact search: query norm once, stored norms, contiguous vector block.
7. Tokenizer gaps: added tokens written in the text ("[CLS]") are not
   matched as specials; no canonical reordering after NFD; model2vec's
   median-length text cut is unverified for very long texts.
8. Stage 5 leftovers: partial (WHERE) and expression indexes.
9. RETURNING, UPDATE … FROM (SQLite features agents use; not in SPEC);
   `SELECT *` over the same table twice without aliases (SQLite errors).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
2026-12-18 23:00 UTC, reflection 6 (10 commits after reflection 5).
- Deep checks: full checking run 2432/2432 after every commit, 0 reports;
  fuzzer 600 s with a new prelude (indexed 300/400-row tables + access
  path queries, so index/join/range paths are reached): 8377 runs × 40
  statements, 0 crashes or sanitizer reports; 8 timeouts, all cross
  joins of 4–144 copies of the 300/400-row tables (mutation repeated
  "JOIN fa"; fuzzer no longer repeats inside those queries). One showed a
  real bug: `fa JOIN fa` made `fa.g` silently bind instead of
  ambiguous_column (fixed).
- Biggest gains: access paths. Rowid lookups (pk_lookup 9.4 → 0.014 s),
  column indexes (index_lookup 16.6 → 0.04 s), index nested-loop joins
  (join3 timeout → 0.02 s; group_by now measured), ranges + ORDER BY
  early stop (range 0.59 → 0.04 s), constant text vector arguments
  (19.6 → 0.12 s per 20 searches). Randomized probes against Python's
  sqlite3 (in the run's scratch space; worth a tools/ script) caught the
  composite-index tie order before commit. Waste: two embed matmul
  experiments (loop interchange, AVX-512) without first checking that
  one thread is already near the AVX2 FMA bound.
- Recurring: order of ties and of rows after INSERT OR REPLACE (table
  order ≠ rowid order) — only visible through group_concat.
- Design vs later stages: access paths live in scan.c (one table),
  access.c (join levels) and colindex.c (sorted positions, in memory,
  rebuilt after open). The stage 8 hybrid query joins docs to CTE temp
  tables without indexes: needs a hash join or temp index there, and the
  planner must see the inner LIMIT queries as indexed searches.
- perf/results.csv: embed_docs_minilm 7.8 → 9.6 s and load_rows 0.15 →
  0.20 s between runs 30 min apart, but same-run A/B shows equal builds:
  machine variance. Only compare within one run.
- Most informative idea next: int8 weights with AVX-512 VNNI for BERT
  (fewer, cheaper MACs) — the full embed_docs_minilm is over 60 s.
- Plan for the next 10 iterations:
  1. embed: the rows of one INSERT on both cores (per-thread scratch, no
     inner split), fast erf/exp → full embed_docs_minilm under 60 s.
  2. Stage 9: minidb_schema, --describe.
  3. Stage 8: window functions row_number/rank/dense_rank.
  4. Stage 8: FTS5 (unicode61, trigram), MATCH, bm25, highlight.
  5. Hybrid plan: hash join / temp index for CTE results; exploration
     session (from 2026-12-19 16:51): vector index IVF/HNSW, int8 BERT.
