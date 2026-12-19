# Progress
Updated: 2026-12-19 00:56 UTC

## Session
Focus: build | since: 2026-12-18 16:51 UTC | next: explore from 2026-12-19 16:51 UTC
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | full run 2432/2432 | checking build: no errors
(No public tests for stages 7–10. Stage 7 works for both models against
numpy references; stage 8: window functions only; stage 9: codes,
positions, hints, minidb_schema, --describe; stage 10: branches of
in-memory databases only, not yet stored in files.)
Benchmarks (quick, 2026-12-19 00:55 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.10GHz, AVX-512; noisy, compare only within one run):
vec_exact 0.039 s (5 q; mostly first-query warm-up, see EXPERIMENTS
Ideas) | vec_index_query 0.122 s (30 q, recall 1.0, flat) | vec_filter50
0.044 s | vec_filter1 0.012 s | embed_query minilm 6 ms, potion <1 ms |
embed_docs minilm 6.6 s, potion 0.009 s (200 texts) | open_query 0.018 s
| open_embed 0.031 s | load_rows 0.179 s | pk_lookup 0.020 s |
index_lookup 0.040 s | range 0.038 s | join3 0.017 s | group_by 0.026 s
| single_inserts 0.126 s | keyword/hybrid: stage 8.
First baseline (perf/results.csv): vec_exact 5.04 s.

## Current task
none (next: Next 0, branches in database files).

## Done (latest 10, newest first)
- Stage 10 (in memory): CREATE BRANCH name [FROM other], USE BRANCH,
  DROP BRANCH [IF EXISTS], minidb_branches (name, parent), --branch,
  --describe branch/branches. branch.c: the current branch lives in
  db->catalog/vindexes, others in Branch structs; a new branch =
  table_clone per table (rows shared via Row.refs). Copies the committed
  state (BEGIN snapshot inside a transaction); USE in a transaction and
  DROP of main/current → transaction_error (code is a guess: SPEC lists
  none for DROP). On a database file CREATE BRANCH fails (internal_error) until
  branches are stored. unittests/sql/branches.sql.
- Stage 9: every error has a hint (db_error_default_hint: generic hint
  per code when the code path gave none; misuse_of_aggregate hints);
  DROP INDEX of an unknown name suggests the closest index and lists
  them. unittests/sql/drop_index_hint.sql.
- Stage 9: `SELECT * FORM t` / `SELECT a FORM t` → syntax_error at FORM,
  hint "expected FROM, found 'FORM'" (SPEC example); `SELECT FROM t` is
  a syntax error. unittests/sql/form_typo.sql; difftest 3600 equal.
- UPDATE/DELETE find rows through the scan's access path (match_rows →
  scan_narrow; Scan.cur = row position): 1000 UPDATE + 200 DELETE by pk
  on 100k rows 2.8 → 0.44 s; randomized DML probe vs SQLite unchanged.
  unittests/sql/dml_access.sql.
- Speed: BERT F32 weights used in place from the mmap'd safetensors (no
  copy at load; copied out before the first batch, as mapped weights
  made embed_docs slower; MINIDB_EMBED_COPY=1 always copies); quick
  open_embed 0.085 → 0.03 s.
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

## Next (at most 10)
0. Stage 10 branches in files: a branch tree (name, parent, catalog
   root) that the meta page points to; store_open loads the --branch
   branch (others lazily on USE), commit writes the current branch's
   catalog root; free pages = unreachable from every branch root;
   Table.root/Snap per branch (table_clone keeps root, so pages are
   shared). Then remove the internal_error in branch_create. Test: 100
   branches of 50 MB grow the file < 5 MB; kill -9 on a branch.
1. Stage 8: FTS5 (unicode61, trigram), MATCH, bm25/rank, highlight;
   planner recognising indexed searches in CTEs; WINDOW w AS (…), ntile,
   other window functions and frames are not supported.
2. embed speed: full embed_docs_minilm ≈ 2000 texts, limit 5 × 60 s
   (bench.py d_part). Next: int8 weights with AVX-512 VNNI, more helper
   threads when nproc > 2, f32 layernorm (softmax exp tried: no gain).
3. Lookups: IN (list) lookups. INSERT OR REPLACE and explicit smaller
   rowids leave rows out of rowid order, so scans (group_concat without
   ORDER BY) differ from SQLite. UPDATE … SET id = id + 1000 WHERE a > 0
   (index on a): SQLite updates in index order and can hit a UNIQUE
   error midway; minidb checks rows in table order and succeeds.
4. Joins: hash join when the inner level has no index; ORDER BY/LIMIT
   through an index.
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
   bind when first run. RETURNING, UPDATE … FROM (not in SPEC);
   `SELECT *` over the same table twice without aliases (SQLite errors).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
2026-12-19 00:00 UTC, reflection 7 (10 commits after reflection 6).
- Deep checks: full checking run 2432/2432 (also after every commit);
  fuzzer 600 s (incl. window queries): 19717 runs × 40 statements, 0
  crashes, sanitizer reports or timeouts.
- Biggest gains: new coverage for hidden tests (stage 8 window functions
  incl. over groups, stage 9 minidb_schema and --describe) and embed
  speed (texts of one INSERT on both cores 7.15 → 6.60 s, AVX2 GELU
  3.24 → 2.80 s per 100 texts, weights used from the mmap: open_embed
  0.09 → 0.033 s). Waste: two speed steps (softmax exp, cached query
  norm) whose gains were below this machine's noise; time CPU (user)
  and alternate ≥ 3 runs before building such small changes.
- Recurring: nothing failing; row order without ORDER BY differs from
  SQLite in places (tests sort those, SPEC "How tests compare").
- Design vs later stages: stage 10 (branches) is not started at all and
  stage 8 FTS5 is missing (keyword and hybrid benchmarks error = 0).
  The COW pager (meta pages, roots per table) suits branches: a branch =
  its own catalog root; pages shared until written. FTS5 needs a new
  table kind (virtual table) with its own inverted index stored as
  tables/trees, and a tokenizer interface (unicode61, trigram).
- perf/results.csv: this run's machine is 2.30 GHz (earlier 2.10 GHz);
  only same-run comparisons are meaningful.
- Most informative idea next: IVF as a vector_index method (exploration
  from 2026-12-19 16:51); full-size vec_index_query is ~90 ms/query flat.
- Plan for the next 10 iterations:
  1. Stage 10: CREATE/USE/DROP BRANCH, minidb_branches, --branch (COW).
  2. Stage 8: FTS5 tables (unicode61), MATCH (words, phrases, AND/OR/NOT,
     prefix, column filter), bm25/rank, highlight; then trigram.
  3. Hybrid plan: CTE LIMIT queries as indexed searches; hash join for
     joins against CTE temp tables.
  4. UPDATE/DELETE through rowid/column-index access paths.
  5. Exploration session: vector_index ivf (then hnsw), int8 BERT.
