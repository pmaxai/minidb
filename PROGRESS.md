# Progress
Updated: 2026-12-19 02:10 UTC

## Session
Focus: build | since: 2026-12-18 16:51 UTC | next: explore from 2026-12-19 16:51 UTC
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | full run 2432/2432 | checking build: no errors
(No public tests for stages 7–10. Stage 7 works for both models against
numpy references; stage 8: window functions, FTS tokenizers; stage 9: codes,
positions, hints, minidb_schema, --describe; stage 10: branches of
in-memory databases only, not yet stored in files.)
Benchmarks (quick, 2026-12-19 02:09 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512; noisy, compare only within one run):
vec_exact 0.030 s (5 q; mostly first-query warm-up, see EXPERIMENTS
Ideas) | vec_index_query 0.118 s (30 q, recall 1.0, flat) | vec_filter50
0.038 s | vec_filter1 0.009 s | embed_query minilm 6 ms, potion <1 ms |
embed_docs minilm 5.7 s, potion 0.009 s (200 texts) | open_query 0.016 s
| open_embed 0.027 s | load_rows 0.146 s | pk_lookup 0.031 s |
index_lookup 0.036 s | range 0.031 s | join3 0.014 s | group_by 0.020 s
| single_inserts 0.122 s | keyword/hybrid: stage 8.
First baseline (perf/results.csv): vec_exact 5.04 s.

## Current task
Stage 8 FTS5, in steps that fit one run: (a) tokenizers — done;
(b) CREATE VIRTUAL TABLE … USING fts5 + INSERT/UPDATE/DELETE/SELECT
with an in-memory inverted index; (c) MATCH query parser; (d) bm25/rank;
(e) highlight; (f) storing it in files. Branches in files (Next 0) need
more than one run; start them at the beginning of a run.

## Done (latest 10, newest first)
- Speed step after IN lookups (2 cores, Xeon @ 2.30GHz): quick bench
  before/after equal except noise. Callgrind of index queries: distance
  ~50%, generic per-row path ~40% (Ideas). New distance method avx2_f32b
  (cosine in f32 over blocks of 32, blocks in f64; distances within 6e-9
  of f64) made default: medians of 3, vec_exact 0.045 → 0.036 s,
  vec_index_query 0.267 → 0.211 s, vec_filter50 0.083 → 0.031 s. Negative
  rounding of cosine distance clamped to 0.
- `col IN (constants)` on the rowid or an indexed column reads only the
  matching rows (scan.c narrow_by_in: keys sorted, each once, column
  affinity on the list values as eval_in): 600 IN queries on 100k rows
  2.27 → 0.23 s. tools/probe_index.py has IN queries (572 equal);
  unittests/sql/in_list_lookup.sql.
- Stage 8 step (a): keyword search tokenizers (fts_tokenize.c/h, kinds
  table: unicode61 with remove_diacritics 0/1/2, tokenchars, separators;
  trigram with case_sensitive, remove_diacritics; byte ranges per token
  for highlight). Tables from tools/gen_fts_unicode.py. tools/fts_tokdiff.py
  vs SQLite FTS5 (fts5vocab instance): 7 specs × 1000 random lines equal.
  Not yet: unicode61 `categories` option. unittests/test_fts_tokenize.c.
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

## Next (at most 10)
0. Stage 10 branches in files: follow the plan in docs/STORAGE.md
   "Branches" (branch tree under the meta root; no eager page frees
   while 2+ branches exist, sweep at open and DROP BRANCH; load a branch
   on first USE, share rows by tree root; snaps/cat_root per branch).
   Then remove the internal_error in branch_create. Test: 100 branches
   of 50 MB grow the file < 5 MB; kill -9 on a branch; reopen + --branch.
1. Stage 8: FTS5 step (b) next (see Current task; tokenizers are in
   fts_tokenize.c), then MATCH, bm25/rank, highlight;
   planner recognising indexed searches in CTEs; WINDOW w AS (…), ntile,
   other window functions and frames are not supported.
2. embed speed: full embed_docs_minilm ≈ 2000 texts, limit 5 × 60 s
   (bench.py d_part). Next: int8 weights with AVX-512 VNNI, more helper
   threads when nproc > 2, f32 layernorm (softmax exp tried: no gain).
3. Lookups: IN (SELECT …) lookups; IN lists in join levels (access.c).
   INSERT OR REPLACE and explicit smaller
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
2026-12-19 01:10 UTC, reflection 8 (13 commits after reflection 7).
- Deep checks: full checking run 2432/2432 (this run, after branches);
  fuzzer 600 s with branch statements and unittests/sql in the corpus:
  16188 runs × 40 statements, 0 crashes, sanitizer reports or timeouts.
- Biggest gains: stage 10 started (in-memory branches, rows shared),
  stage 9 polish (hint on every error, FORM typo, DROP INDEX names), and
  UPDATE/DELETE through access paths (2.8 → 0.44 s). Waste: a speed step
  chased a quick vec_exact gap (0.029 → 0.035 s) that was code placement:
  callgrind showed equal instructions. For timings under ~50 ms, compare
  callgrind instruction counts first, then decide whether to profile.
- Recurring: nothing failing. Quick vec_exact (5 queries) is dominated by
  a first-query warm-up after bulk inserts (7–9 ms vs 4.5 ms later).
- Design vs later stages: loading every table at open will not scale to
  100 file branches → per-branch lazy loading, deferred page frees while
  branches share pages (plan in docs/STORAGE.md). FTS5 is still missing,
  so keyword/hybrid benchmarks score nothing; it is the largest gap.
- perf/results.csv: runs alternate between 2.10 and 2.30 GHz machines.
- Most informative idea next: contiguous aligned vector block per column
  (warm-up, SIMD, mmap) and IVF in the exploration session (from 16:51).
- Plan for the next 10 iterations:
  1. Branches in files (STORAGE.md plan); kill -9 and reopen on a branch.
  2. FTS5 tables (unicode61), MATCH, bm25/rank, highlight; then trigram.
  3. Hybrid plan: CTE LIMIT queries as indexed searches.
  4. Contiguous vector block per column, measured on all vec_* benches.
  5. Exploration session: vector_index ivf (then hnsw), int8 BERT.
