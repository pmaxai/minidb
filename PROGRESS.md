# Progress
Updated: 2026-12-19 19:20 UTC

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
Benchmarks (full, 2026-12-19 18:05 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512 + AMX; ±20% noise, compare only within one run):
vec_exact 0.136 s (10 q, sq8) | vec_index_query 0.112 s (100 q, recall 1.0,
ivf) | filter50 0.049 s | filter1 0.187 s | index_build 0.61 s |
index_insert 0.073 s | embed_query minilm 2 ms | embed_docs minilm 6.1 s,
potion 0.067 s | keyword 0.24 s | hybrid 1.02 s | load_rows 1.2 s |
pk_lookup 0.17 s | index_lookup 0.99 s | range 0.84 s | join3 0.070 s |
group_by 0.38 s | single_inserts 1.69 s | open_query 0.002 s | open_embed 0.020 s.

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
2026-12-19 19:20 UTC, reflection 18 (16 commits after reflection 17;
exploration session).
- Deep checks: full checking run 2579/2579, sql_regress 66/66, probes
  (vec_index, filter_scan, fts_topk, group/agg/window, index/range/desc)
  equal; fuzzer 600 s: 14551 runs, 0 problems.
- Gains: filter_scan columns (filter1 5x, hybrid -30%); ivf far-query
  check (hybrid vector part 16.6 -> 8.9 ms) and AMX placement (build 0.64
  -> 0.31 s, better lists); a second CREATE INDEX no longer invalidates
  the first (index_lookup/range benches scanned and rebuilt); list-scan
  prefetch (range 3-6x); keyword bags scored from posting counts (2x);
  AMX kernel chunks + fused GELU (~10%); int GROUP BY keys (-25%).
  Waste: int8 tiles (accuracy 0.989 < 0.99), direct tile stores, weight
  prefetch, a prefix bitmap (no measurable gain): all recorded, dropped.
- Recurring/design: caches must hold Row.refs (done for all); several
  per-table caches (vcache, colcache, colidx, fts) each sync by Row
  pointer: one shared row snapshot would cut refcount work (Ideas).
  Measuring: the machine got ~30% slower during the session; only
  same-run alternations are trustworthy (used throughout).
- Next 10 iterations (exploration until 00:35, then build):
  1. A fresh full benchmark for README/PROGRESS; docs.
  2. Remaining search costs: hybrid ~13 ms/q (vector scan floor ~7 ms),
     phrase/prefix keyword queries (1-1.3 ms), embed tile kernel (20-40%
     of AMX peak).
  3. Build session: hidden-test risks first (stages 8-10 have no public
     tests): re-read SPEC 8-10 and probe them against sqlite3 where possible.
