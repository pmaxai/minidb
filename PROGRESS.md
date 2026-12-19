# Progress
Updated: 2026-12-19 23:30 UTC

## Session
Focus: explore (areas vector_scan, text_index, embed, storage_commit) | since: 2026-12-19 16:35 UTC | next: build from 2026-12-20 00:35 UTC
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | stage7 147/147 | full run 2579/2579 | checking build: no errors
(Stage 7 public tests arrived 2026-12-19 12:21 CET: all pass, every cosine
1.00000 (tools/stage7_cos.py). No public tests for stages 8–10. Stage 8:
window functions, fts5 tables, MATCH, t('q'), bm25/rank, highlight,
posting + forward index, top-k; stage 9: codes, positions, hints, schema,
--describe; stage 10: branches in memory and files.)
Benchmarks (full, 2026-12-19 ~22:10 UTC, two runs, perf/results.csv; machine:
2 cores, Intel Xeon @ 2.30GHz, AVX-512 + VNNI + AMX; slow phase, ±25%):
vec_exact 0.051-0.055 s | vec_index_query 0.050-0.055 s (recall 1.0) |
filter50 0.024-0.026 s | filter1 0.027-0.028 s | index_build 0.25-0.28 s |
index_insert 0.058-0.060 s | embed_query minilm 2 ms | embed_docs minilm
5.3-5.6 s, potion 0.045 s | keyword 0.026-0.031 s | hybrid 0.39-0.42 s
(0.30 s at 21:45) | load_rows 1.08-1.10 s | pk_lookup 0.18-0.24 s |
index_lookup 0.51-0.52 s | range 0.21-0.24 s | join3 0.060-0.065 s |
group_by 0.22 s | single_inserts 1.35-1.46 s | open_query 0.002 s |
open_embed 0.022-0.024 s.

## Current task
Exploration (until 00:35 UTC), search speed. This evening: vector_scan
4-bit first filter + bulk-load coding + selective-WHERE use of the copy,
keyword pair postings and scoring fast paths, embed alignment, potion
tokenizer/accumulation, commit pointer skip (EXPERIMENTS has all
numbers). Then the build session: hidden-test risks (stages 8-10).

## Done (latest 10, newest first)
- Robustness (2026-12-19 22:30-23:30): limits that answer too_complex
  instead of crashing or exhausting memory: output 512 MB, text/blob 256
  MiB, statement memory 1.5 GB, queries nested 200 (parser) / 400
  (running), expression height 1000 incl. operator chains (100000 `+`
  overflowed the stack); MATCH chains past 64 operands built balanced
  (50000 ORs overflowed; results and bm25 = SQLite). New checks:
  tools/fuzz_file.py (damaged files: 560 runs, 0 problems), 20 extra
  kill-crash configs (240 rounds ok), ~60 pathological inputs in both
  builds. Speed: sq8 int8 dots with stored code sums (2 vpdpbusd per 64
  dims) + whole-row prefetch of 4-bit survivors (candidate pass far
  8.8 -> 6.9 ms, near 3.1 -> 2.4 ms).
- Exploration evening (2026-12-19 19:50-22:10, full bench before -> after,
  same machine): vec_exact 0.141 -> 0.051 s (bulk INSERT codes the int8
  copy; 4-bit first filter on VNNI; VNNI int8 kernel), vec_filter1 0.048
  -> 0.027 s (selective WHERE reads the existing copy), vec_index_insert
  0.107 -> 0.058 s (commit compares unchanged rows as pointers), keyword
  0.092 -> 0.026 s (pair postings for phrases, prefix bitmap, one-term /
  flat-OR scoring from counts, shared parse), embed_docs minilm 6.4 ->
  5.3 s (64-byte aligned AMX buffers, ~512-row batches), potion 0.064 ->
  0.045 s (ASCII tokenizer table, AVX2 row sums). Fixed: `col MATCH 'a
  NOT b'` dropped rows holding b in another column (fts_col_not.sql);
  a huge LIMIT overflowed the keyword heap (limit_huge.sql caught it).
- Exploration filter_scan: method columns (src/colcache.c), contiguous
  numeric column copies for WHERE's leading `col op number` terms (scans,
  vector top-k, semi-join list); new default: full vec_filter1 0.25 ->
  0.044 s, hybrid 0.98 -> 0.68 s; tools/probe_filter_scan.py.
- Exploration embed: method bert_amx (src/amx.c): linear layers and
  attention on AMX bf16 tiles, new default where the CPU has AMX; full
  embed_docs_minilm 55.9 -> 7.0 s, embed_query 5 -> 2 ms; stage7 worst
  cosine 0.99997. Also AVX2 layernorm (17% of the AMX path).
- Exploration vector_scan: method sq8 (src/vcache.c), int8 copies with
  rigorous distance bounds, exact re-rank; new default: full vec_exact
  0.264 -> 0.148 s, hybrid 1.83 -> 1.33 s; probe_vec_index --area
  vector_scan. Fixed on the way: caches keyed by Row pointer (vcache,
  ivf) could see a reused address as unchanged; they now hold Row.refs.
- Exploration vector_index: method ivf (src/ivf.c), exact clustered
  search, now the default: full vec_index_query 2.89 -> 0.126 s, filter50
  0.98 -> 0.051 s, build 0.64 s; tools/probe_vec_index.py (== flat).
- Join loop order as SQLite's planner (up to 4 inner tables, cost over
  every permutation; LEFT reduced by WHERE), covering index scans.
- Row order as SQLite: DESC walks indexes backwards, ORDER BY terms fixed
  by WHERE dropped, indexes used at any table size, GROUP BY tie order
  (probe_desc, probe_group_order). IN (SELECT …) hash sets (56 s -> 0.6
  s), first-statement point reads on files (open_query 0.013 -> 0.002 s),
  numeric WHERE fast path in the vector top-k (filtered -13..-24%).
- Scans in rowid order as SQLite (rows that leave it are sorted at the
  statement's end), GROUP BY output in key order, UPDATE … SET rowid;
  tools/probe_scan_order.py, probe_group_order.py equal to sqlite3.
  Stage 9: indexes listed in creation order (kept in the file).
  EXPLAIN [QUERY PLAN] (access paths, vector/keyword top-k, methods).
  Speed: prefetch in the vector top-k (exact 200k x 384: 2.9 -> 2.3 s
  per 100 queries; filtered 2.52 -> 2.11 s); AVX-512 4x4 matmul dropped.

## Next (at most 10)
0. Row order vs SQLite's planner, left: automatic covering indexes order
   ties by their extra columns; several covering indexes; IN lists on
   inner join levels (probe_join_order ~18 of 240 differ in order).
1. Stage 8: FTS5 differences left are `NEAR`/`^` inside NOT/OR (not in
   SPEC's list; probe_fts_topk shows 0-2 per 600). Aggregates OVER (…) and
   explicit frames are not supported (not in SPEC).
2. (Done 22:15: tools/tokdiff.py builds tools/tok_driver.c itself; the
   stale build/test_tokenizer had no source. 0 of 12000 texts differ.)
3. embed: processors without AMX run bert_f32 or the vdpbf16ps kernel;
   first embed() ~21 ms (tokenizer.json parse, weight packing).
4. Lookups: IN (SELECT …) index lookups (correlated: bind-time check).
   UPDATE … SET id = id + 1000 WHERE a > 0 (index on a): SQLite updates
   in index order and can hit a UNIQUE error midway; minidb succeeds.
5. Joins: hash join when the inner level has no index; EXPLAIN QUERY
   PLAN lists one flat list (no subquery tree / parent ids).
6. Vector search: int8/4-bit copies and ivf lists are rebuilt after
   reopening a file (~0.1 s / ~0.3 s per 200k x 384): persist them?
7. Tokenizer gaps: added tokens written in the text ("[CLS]") are not
   matched as specials; no canonical reordering after NFD.
8. Stage 5 leftovers: partial (WHERE) and expression indexes.
9. Branches in files: every branch is loaded at open (lazy on first USE).

## Parked (tried 3 times)

## Disputed tests
- Not a test: SPEC "SQL behaviour" says a REAL turned into text uses the
  shortest digits that read back; the tests are "generated from real
  SQLite" 3.52+ (they expect (0.1 + 0.2) || '' = 0.30000000000000004,
  which older SQLite prints as 0.3), and 3.52+ prints 15 digits if they
  read back, else 17 (1/3.0 -> 0.33333333333333332). minidb follows real
  SQLite since 2026-12-19.

## Reflection (latest only; older ones in docs/history.md)
2026-12-19 22:25 UTC, reflection 20 (21 commits after reflection 19;
exploration session).
- Deep checks: full checking run 2579/2579, sql_regress 68/68, probes
  (vec_index, vector_scan, filter_scan, semi, fts_topk with DML in both
  builds, index, range, dml, branch_file, point; tokdiff 12000 texts)
  equal. Fuzzer 600 s: 13036 runs, 1 problem: a 100 KB text over a 300 x
  300 join made a 9 GB output line (OOM abort); now too_complex past 512
  MB (output_limit.sql).
- Gains: keyword 3.5x (pair postings, prefix bitmap, scoring from counts,
  one parse per statement), vec_filter1 -30% (selective WHERE reads the
  int8 copy), vec_index_insert -45% (commit skips unchanged rows as
  pointers), potion -40% (ASCII tokenizer table, AVX2 sums), a real FTS
  bug (`col MATCH 'a NOT b'`). Waste: bm25 quotient table, f32 layernorm,
  inlined int8 loop, prefetch distances (measured, dropped). Mistake: the
  running top-k pushed with a heap sized by LIMIT (near INT64_MAX):
  sql_regress caught it one commit later -> run sql_regress before every
  commit, not only tests/run.py.
- Recurring/design: scans of copies are memory-bound (fewer bytes beat
  faster kernels); per-statement work (~12k instructions per point
  lookup, ~45% lexer + parser) bounds the lookup benchmarks; range
  aggregates read scattered rows (446 us each, Ideas). Statement output
  is buffered whole by design (errors replace it): hence the cap.
- Trend: nothing slower (same-machine runs); the machine's speed varies
  by ~30% across hours.
- Next 10 iterations: 1. build session from 00:35: hidden-test risks of
  stages 8-10 (SPEC lists, probes vs sqlite3); 2. range aggregates from
  column copies; 3. first embed() (~21 ms); 4. persist vector copies;
  5. per-statement overhead (lexer/parser).
