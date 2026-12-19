# Progress
Updated: 2026-12-19 18:05 UTC

## Session
Focus: explore (areas vector_index, vector_scan) | since: 2026-12-19 16:35 UTC | next: build from 2026-12-20 00:35 UTC
Experiment in progress: exp/embed-amx (minilm linear layers on AMX bf16 tiles, weights packed at load), started 2026-12-19 17:35 UTC
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | stage7 147/147 | full run 2579/2579 | checking build: no errors
(Stage 7 public tests arrived 2026-12-19 12:21 CET: all pass, every cosine
1.00000 (tools/stage7_cos.py). No public tests for stages 8–10. Stage 8:
window functions, fts5 tables, MATCH, t('q'), bm25/rank, highlight,
posting + forward index, top-k; stage 9: codes, positions, hints, schema,
--describe; stage 10: branches in memory and files.)
Benchmarks (full, 2026-12-19 15:40 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512; ±20% noise, compare only within one run):
vec_exact 0.21 s (10 q) | vec_index_query 2.63 s (100 q, recall 1.0,
flat) | filter50 1.02 s | filter1 0.32 s | index_insert 0.12 s |
embed_query minilm 6 ms | embed_docs minilm 60.6 s, potion 0.078 s |
keyword 0.22 s | hybrid 1.43 s | load_rows 1.39 s | pk_lookup 0.21 s |
index_lookup 1.03 s | range 0.77 s | join3 0.065 s | group_by 0.34 s |
single_inserts 1.54 s | open_query 0.002 s | open_embed 0.015 s.

## Current task
Exploration (until 00:35 UTC), now area embed: full embed_docs minilm is
60 s per 2000 texts, the slowest benchmark. Approaches (EXPERIMENTS
"Ideas"): 1 AMX bf16 tiles for the linear layers (this Xeon has AMX;
unusual, biggest gain), 2 AVX512-BF16 dot products (portable fallback),
3 int8 weights + dynamic int8 activations (VNNI/AMX int8). Building 1 on
exp/embed-amx; then 2 if time. Earlier today: ivf and sq8 merged.

## Done (latest 10, newest first)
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
- Semi-join filter (access.c access_plan_semi): `WHERE a.x IS NOT NULL OR
  b.y IS NOT NULL` over levels joined by `colk = col0` skips level-0 rows
  whose key no such level holds (numeric keys only); tools/probe_semi.py.
- Keyword top-k (scan_rank_topk, fts_match_topk) and forward index
  (fts_index.c: row tokens as term ids, rows pinned by refs, append-only
  updates at INSERT); tools/probe_fts_topk.py (identical to the scan
  method), unittests/sql/fts_index_append.sql.
- minidb_schema and --describe list tables in creation order (Table.seq,
  kept by clones/branches/renames; the catalog record is written by seq
  so files keep it). --describe compares lists in order (tests/run.py
  subset), so a two-table describe test depended on it.
- Subqueries that never run report their binding errors as SQLite's
  prepare (select.c check_unrun dry runs, Db.dry); tools/probe_unrun.py
  4800 random statements equal to sqlite3; subquery_unrun.sql.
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
2. embed speed (exploration): embed_docs_minilm 62 s full (compute-bound
   f32 ~94 GFLOP/s), embed_query 5 ms (weight-bandwidth bound: 90 MB of
   f32 per pass): bf16 (avx512_bf16) / int8 (VNNI) weights, AMX tiles.
   Lazy tables beyond the first point read (each table on first use).
3. Lookups: IN (SELECT …) index lookups (subquery may be correlated:
   needs a bind-time check).
   UPDATE … SET id = id + 1000 WHERE a > 0 (index on a): SQLite updates
   in index order and can hit a UNIQUE error midway; minidb succeeds.
4. Joins: hash join when the inner level has no index (temp tables get
   automatic indexes now); ORDER BY/LIMIT through an index. EXPLAIN
   QUERY PLAN lists one flat list (no subquery tree / parent ids).
5. Stage 9 leftovers: none known (`x AND 0` folds at parse as SQLite).
6. Exact search: stored norms, contiguous vector block (query norm once
   tried: no clear gain).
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
2026-12-19 16:30 UTC, reflection 16 (14 commits after reflection 15).
- Deep checks: full checking run 2579/2579, sql_regress all ok (all new
  files checked against sqlite3 when written); fuzzer 600 s: 7391 runs,
  0 problems. A crash on FROM-less queries in my covering-scan code was
  caught by the tests before commit.
- Gains: plan-dependent row order now close to SQLite's: join loop order
  for up to 4 inner tables (cost over permutations), covering index
  scans (also a join's outer table), IN-list lookups on the outer table;
  compounds keep SQLite's equal rows and column affinity; `x AND 0`
  folds at parse; `col MATCH … AND t MATCH …` scores the AND. Waste: an
  automatic-covering-index emulation that made the order probe worse
  (dropped, EXPERIMENTS Ideas).
- Recurring: none. Design: the planner imitation is now a real cost
  model (access.c perm_cost); keep it the single place for join order.
- Speed: the build session ends with the flat vector scan still the main
  search cost (26 ms/query at 200k); the exploration starts now.
- Plan for the next 10 iterations:
  1. Exploration vector_index (16:51-00:51): exact IVF with
     triangle-inequality pruning, then an approximate variant; WHERE per
     candidate; measured against flat (EXPLAIN shows the method).
  2. Persist or lazily rebuild the index; INSERT/UPDATE/DELETE upkeep.
  3. Then embed: cache of recent texts; bf16/int8 weights (exploration).
