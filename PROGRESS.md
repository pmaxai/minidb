# Progress
Updated: 2026-12-19 21:05 UTC

## Session
Focus: explore (areas vector_index, vector_scan, embed, filter_scan) | since: 2026-12-19 16:35 UTC | next: build from 2026-12-20 00:35 UTC
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | stage7 147/147 | full run 2579/2579 | checking build: no errors
(Stage 7 public tests arrived 2026-12-19 12:21 CET: all pass, every cosine
1.00000 (tools/stage7_cos.py). No public tests for stages 8–10. Stage 8:
window functions, fts5 tables, MATCH, t('q'), bm25/rank, highlight,
posting + forward index, top-k; stage 9: codes, positions, hints, schema,
--describe; stage 10: branches in memory and files.)
Benchmarks (full, 2026-12-19 ~21:00 UTC, two runs, perf/results.csv; machine:
2 cores, Intel Xeon @ 2.30GHz, AVX-512 + VNNI + AMX; slow phase, ±25%):
vec_exact 0.059 s | vec_index_query 0.041-0.047 s (recall 1.0) | filter50
0.024 s | filter1 0.032 s | index_build 0.32-0.37 s | index_insert 0.09-0.11
s | embed_query minilm 2 ms | embed_docs minilm 5.6-5.7 s, potion 0.064-0.092
s | keyword 0.10-0.13 s | hybrid 0.41-0.48 s | load_rows 0.98-1.23 s |
pk_lookup 0.21 s | index_lookup 0.58-0.63 s | range 0.16-0.26 s | join3
0.063-0.069 s | group_by 0.31 s | single_inserts 1.5-1.6 s | open_query
0.002 s | open_embed 0.022 s.

## Current task
Exploration (until 00:35 UTC). Merged today: ivf (vector_index), sq8
(vector_scan), bert_amx (embed), columns (filter_scan: numeric column
copies; filter1 5x, hybrid -30%). Next: bert_amx follow-ups (one QKV
product, fused GELU), int8 tiles; filter_scan for IN/BETWEEN/text;
sq8 codes inside ivf lists (EXPERIMENTS "Ideas").

## Done (latest 10, newest first)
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
- Stage 7: embed() purpose prompts from config_sentence_transformers.json
  (tools/probe_prompts.py); tensors under a `bert.` prefix accepted.
- Vector top-k pushdown (vecscan.c scan_vec_topk): distances in one loop
  on all cores, only rows that can reach the first k go on; full
  vec_index_query 6.5 -> 2.6 s, vec_exact 0.60 -> 0.27 s, hybrid -> 1.4 s;
  tools/probe_vec_topk.py. sum/total/avg with SQLite's KBN summation.
- Real -> text as SQLite 3.52+ (format_real: 15 digits if they read back,
  else 17 rounded 19 -> 18 -> 17; subnormals 17). tools/realtext.py: 93–100%
  equal to sqlite3 3.53.1 per value class (was 36–90%).

## Next (at most 10)
0. Row order vs SQLite's planner, left: automatic covering indexes
   order ties by their extra columns (tried: worse, EXPERIMENTS Ideas);
   several covering indexes (SQLite's size estimate decides); IN lists
   on inner join levels. probe_join_order ~18 of 240 differ in order.
1. Stage 8: per-row MATCH/bm25 tests are ~2000 instructions per
   candidate (phrase_at loops; ideas: per-term position bitmasks);
   aggregates
   OVER (…) and explicit frames are not supported (not in SPEC).
   Real -> text: SQLite also uses 17 digits for ~3–7% of values whose 15
   digits read back (its own check; tools/realtext.py shows examples).
2. embed speed: bert_amx is the default (AMX tiles); left: one QKV
   product, fused GELU write-back, int8 tiles; processors without AMX
   still run bert_f32 (an AVX512-BF16 method would help Zen 4 / Cooper
   Lake). Lazy tables beyond the first point read (each table on first use).
3. Lookups: IN (SELECT …) index lookups (subquery may be correlated:
   needs a bind-time check).
   UPDATE … SET id = id + 1000 WHERE a > 0 (index on a): SQLite updates
   in index order and can hit a UNIQUE error midway; minidb succeeds.
4. Joins: hash join when the inner level has no index (temp tables get
   automatic indexes now); ORDER BY/LIMIT through an index. EXPLAIN
   QUERY PLAN lists one flat list (no subquery tree / parent ids).
5. Stage 9 leftovers: none known (`x AND 0` folds at parse as SQLite).
6. Vector search: sq8 codes are rebuilt after reopening (~50 ms per 200k
   × 384) and ivf lists too (~0.6 s): persist both? sq8 inside ivf lists.
7. Tokenizer gaps: added tokens written in the text ("[CLS]") are not
   matched as specials; no canonical reordering after NFD; model2vec's
   median-length text cut is unverified for very long texts.
8. Stage 5 leftovers: partial (WHERE) and expression indexes. RETURNING,
   UPDATE … FROM (not in SPEC).
9. Compounds: done (equal-row choice and column affinity as SQLite:
   compound_equal_rows.sql, compound_affinity.sql).
10. Branches in files: every branch is loaded at open; lazy loading on
   first USE would cut open time with many changed branches.

## Parked (tried 3 times)

## Disputed tests
- Not a test: SPEC "SQL behaviour" says a REAL turned into text uses the
  shortest digits that read back; the tests are "generated from real
  SQLite" 3.52+ (they expect (0.1 + 0.2) || '' = 0.30000000000000004,
  which older SQLite prints as 0.3), and 3.52+ prints 15 digits if they
  read back, else 17 (1/3.0 -> 0.33333333333333332). minidb follows real
  SQLite since 2026-12-19.

## Reflection (latest only; older ones in docs/history.md)
2026-12-19 20:55 UTC, reflection 19 (15 commits after reflection 18;
exploration session).
- Deep checks: full checking run 2579/2579, sql_regress 66/66, probes
  (vector_scan incl. dims 130–1000 and the check build) equal; fuzzer
  600 s: 14942 runs, 0 problems.
- Gains: exact vector search 3-4x in two steps: a bulk INSERT codes the
  int8 copy (no 50 ms first-query coding) and a 4-bit copy filters first
  (the scan is memory-bound: fewer bytes, not faster kernels: the VNNI
  kernel alone gave 5-10%); ivf skips list members by int8 bounds
  (vec_index_query ~0.085 -> 0.05 s); embed buffers 64-byte aligned
  (-12%); parser exits early on , and ) (load_rows -15%).
  Waste: embed batching (neutral on 2 cores, kept), aligned int8 codes
  (no gain, not kept), the fuzzer run I broke by rebuilding minidb-check
  under it (rule: no builds while tools/fuzz.sh runs).
- Recurring/design: scans of copies hit memory bandwidth (14 GB/s per
  core, 18-28 GB/s on 2, varying by hour); next gains come from reading
  less. The int8/4-bit copies are rebuilt after reopening a file (not
  persisted). bert.c and vcache.c crossed 800 lines: split (bert_ops.c,
  vcache_kern.c).
- Trend (perf/results.csv, same machine): nothing slower over the day;
  single_inserts flat at ~1.6-1.7 s (166 us per commit) is the one
  benchmark not touched for a while.
- Next 10 iterations (exploration until 00:35, then build):
  1. A fresh full benchmark for README/PROGRESS; docs.
  2. single_inserts: 166 us per one-row transaction, of which two
     fdatasync ~50 us each (data, then meta): one sync with per-commit
     page checksums in the meta is possible but risky (Ideas).
  3. (Checked: file mode is not slower for indexed queries; an earlier
     gap was the machine's noise.)
  4. Build session: hidden-test risks first (stages 8-10 have no public
     tests): re-read SPEC 8-10 and probe them against sqlite3.
