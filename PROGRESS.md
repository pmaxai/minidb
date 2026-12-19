# Progress
Updated: 2026-12-19 15:35 UTC

## Session
Focus: build | since: 2026-12-18 16:51 UTC | next: explore from 2026-12-19 16:51 UTC
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | stage7 147/147 | full run 2579/2579 | checking build: no errors
(Stage 7 public tests arrived 2026-12-19 12:21 CET: all pass, every cosine
1.00000 (tools/stage7_cos.py). No public tests for stages 8–10. Stage 8:
window functions, fts5 tables, MATCH, t('q'), bm25/rank, highlight,
posting + forward index, top-k; stage 9: codes, positions, hints, schema,
--describe; stage 10: branches in memory and files.)
Benchmarks (quick, 2026-12-19 11:14 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512; ±20% noise, compare only within one run):
vec_exact 0.023 s (5 q) | vec_index_query 0.101 s (30 q, recall 1.0,
flat) | vec_filter50 0.033 s | vec_filter1 0.011 s | embed_query minilm
4 ms | embed_docs minilm 5.4 s, potion 0.007 s | keyword 0.034 s | hybrid
0.173 s | load_rows 0.143 s | pk_lookup 0.014 s | join3 0.016 s.
Full keyword/hybrid (2026-12-19 12:00): keyword 2.17 -> 0.31 s (200 q,
200k docs; SQLite in-process 1.12 s), hybrid 4.19 -> 2.75 s (30 q; vector
top-50 scan ≈ 2.7 s of it before the outer-join fix).

## Current task
Build until 16:51 UTC, then explore (vector_index ivf, EXPERIMENTS
"Plan"). Reflection 13 done 14:20 UTC. Not in SPEC and not done (seen
with an ok/error probe vs sqlite3): CREATE TABLE AS, TEMP tables, UPSERT,
RETURNING, expression/partial indexes, views, triggers, PRAGMA, VACUUM.

## Done (latest 10, newest first)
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
- Speed, other queries: tables read before the first statement that needs
  them (open_embed 0.22 -> 0.013 s); parser literals inline + operator
  lengths + reader byte skips (load_rows 1.7 -> 1.2 s); pager page cache
  (single_inserts -20%); CREATE INDEX sorts at once (range -30%); reader
  no longer moves the buffer per statement.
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
- Two MATCH terms on one fts5 table (`t MATCH 'a' AND t MATCH 'b'`):
  bm25/rank/highlight use their AND, as SQLite (FtsMatchCache.and_prev,
  fts_match.c aux_query); 240 random queries equal to sqlite3;
  unittests/sql/fts_two_match.sql.
## Next (at most 10)
0. Row order vs SQLite's planner: join loop order is FROM order; SQLite
   may put a table it can look up by rowid/index inside (e.g. `a JOIN b
   ON a.id = b.x`, b scanned outside) → different order without ORDER BY.
1. Stage 8: per-row MATCH/bm25 tests are ~2000 instructions per
   candidate (phrase_at loops; ideas: per-term position bitmasks);
   `col MATCH 'x' AND t MATCH 'y'` scores only the last MATCH; aggregates
   OVER (…) and explicit frames are not supported (not in SPEC).
   Real -> text: SQLite also uses 17 digits for ~3–7% of values whose 15
   digits read back (its own check; tools/realtext.py shows examples).
2. embed speed (exploration): embed_docs_minilm 62 s full (compute-bound
   f32 ~94 GFLOP/s), embed_query 5 ms (weight-bandwidth bound: 90 MB of
   f32 per pass): bf16 (avx512_bf16) / int8 (VNNI) weights, AMX tiles.
   open_query 0.18 s: a rowid point lookup still loads the whole table;
   per-table lazy loading + B-tree point reads would make it ~10 ms.
3. Lookups: IN (SELECT …) lookups; IN lists in join levels (access.c).
   UPDATE … SET id = id + 1000 WHERE a > 0 (index on a): SQLite updates
   in index order and can hit a UNIQUE error midway; minidb succeeds.
4. Joins: hash join when the inner level has no index (temp tables get
   automatic indexes now); ORDER BY/LIMIT through an index. EXPLAIN
   QUERY PLAN lists one flat list (no subquery tree / parent ids).
5. Stage 9 leftovers: `x AND 0`: SQLite skips names below it at prepare; minidb runs the
   left side first (error if it is bad).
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
- Not a test: SPEC "SQL behaviour" says a REAL turned into text uses the
  shortest digits that read back; the tests are "generated from real
  SQLite" 3.52+ (they expect (0.1 + 0.2) || '' = 0.30000000000000004,
  which older SQLite prints as 0.3), and 3.52+ prints 15 digits if they
  read back, else 17 (1/3.0 -> 0.33333333333333332). minidb follows real
  SQLite since 2026-12-19.

## Reflection (latest only; older ones in docs/history.md)
2026-12-19 15:15 UTC, reflection 14 (10 commits after reflection 13).
- Deep checks: full checking run 2579/2579, sql_regress all ok; fuzzer
  600 s: 7772 runs, 0 problems. New differential probes all equal to
  sqlite3: probe_scan_order, probe_group_order, probe_in_set.
- Gains: x IN (SELECT …) was O(rows × values) (56 s for 200k × 20k) ->
  hash set (0.58 s); scans in rowid order and GROUP BY in key order
  (LIMIT without ORDER BY, group_concat now pick SQLite's rows; probes
  showed 60–150 differences per 400 statements before); UPDATE SET rowid;
  stage 9 index lists in creation order; EXPLAIN QUERY PLAN; vector scan
  prefetch -20% (exact) / -16% (filtered). Waste: AVX-512 4x4 matmul
  (slower; the AVX2 kernel is already ~63% of peak).
- Recurring: none. Design: behaviour that depends on row order (scans,
  groups) was decided by data structure accidents; now explicit (sorted
  at statement end, groups sorted). Other order-dependent spots to check:
  DISTINCT output order (first seen, as SQLite without an index), compound
  SELECT order (UNION sorts in SQLite), window partitions.
- Design vs speed: vector search is memory-bound (prefetch got the scan
  to ~13 GB/s of ~18); only fewer bytes per query (IVF, quantized copies)
  can go further: the exploration at 16:51.
- perf/results.csv: no drift (same machine type, ±20%).
- Plan for the next 10 iterations:
  1. 16:51 UTC: exploration vector_index ivf (EXPERIMENTS "Plan"),
     measured against flat with EXPLAIN showing the method.
  2. Second method: sq8 quantized copy + exact re-rank (exact results).
  3. Check UNION/DISTINCT output order against sqlite3 (probe_compound
     compares sorted?).
  4. Later explorations: embed bf16/int8 weights (AMX); lazy tables with
     B-tree point reads (open_query).
  5. IN (SELECT …) index lookups when the subquery is small.
