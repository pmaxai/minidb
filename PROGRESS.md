# Progress
Updated: 2026-12-20 10:25 UTC

## Session
Focus: build | since: 2026-12-20 00:05 UTC | next: explore from 2026-12-21 00:05 UTC (first: residual 4-bit codes, EXPERIMENTS Ideas)
Experiment in progress: none
Last run: finished

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | stage7 147/147 | full run 2579/2579 | checking build: no errors
(Stage 7 public tests arrived 2026-12-19 12:21 CET: all pass, every cosine
1.00000 (tools/stage7_cos.py). No public tests for stages 8–10. Stage 8:
window functions, fts5 tables, MATCH, t('q'), bm25/rank, highlight,
posting + forward index, top-k; stage 9: codes, positions, hints, schema,
--describe; stage 10: branches in memory and files.)
Benchmarks (full, 2026-12-19 ~23:30 UTC, perf/results.csv; machine: 2 cores,
Intel Xeon @ 2.30GHz, AVX-512 + VNNI + AMX; noisy, ±25%): vec_exact
0.053 s | vec_index_query 0.048 s (recall 1.0) | filter50 0.027 s |
filter1 0.031 s | index_build 0.27 s | index_insert 0.056 s | embed_query
minilm ~1 ms | embed_docs minilm 5.1 s, potion 0.038 s | keyword 0.035 s
| hybrid 0.28 s | load_rows 1.10 s | pk_lookup 0.30 s (0.21-0.24
alternated) | index_lookup 0.58 s | range 0.28 s | join3 0.064 s |
group_by 0.25 s | single_inserts 1.32 s | open_query 0.002 s |
open_embed 0.019 s.

## Current task
Build session: hidden-test risks of stages 6-10 (robustness: done today
- limits, damaged files, disk full, unopenable paths; next: SPEC lists
for stages 8-10 against sqlite3 probes, then the Next list).

## Done (latest 10, newest first)
- Build session (2026-12-20 09:50-10:25 UTC), correctness: error codes
  limited to the SPEC table (+ no_such_index); runtime type errors at the
  statement start; SQLite numeric edges (-9223372036854775809 real,
  -(9223372036854775808) integer, -0x8000000000000000 error, CAST text
  AS NUMERIC within 2^51, -2^63 reals stay real); new probes
  probe_numbers, probe_num_affinity, probe_cmp_affinity,
  probe_text_index (all 0 differ). Speed: pwritev page runs
  (vec_index_insert -10%), numeric compare fast path + no group hash
  without GROUP BY (range aggregates -20% instructions).
- Build session (2026-12-20 08:45-09:50 UTC): embed_docs_minilm 5.38 ->
  4.65 s (polynomial GELU, cubic softmax exp, K transposes, fused
  residual+LN); embed_docs_potion 0.042 -> 0.027 s (2 threads, f32 sums,
  word-wise hash, SQL text by memchr); vec_index_build 0.27 -> 0.22 s
  (argmax in the AMX write-back); load_rows -6% (lexer switch); ints
  without printf; SQL: CREATE TABLE AS, IS [NOT] DISTINCT FROM, LIMIT
  datatype mismatch, MATCH checked at bind, window misuse code.
- Speed, build session (2026-12-20 08:00-08:45 UTC): commits sync once
  (the meta page lists the pages written with checksums, checked at
  open; single_inserts 1.46 -> 1.07 s); first embed(): tokenizer thread,
  transposed tile packing, potion rows in place (fresh-process embed()
  minilm 17.2 -> 15.5 ms, potion 22.6 -> 8.7 ms). Measured, not kept:
  GELU rcp14 (-2.8%), IVF gather prefetch, THP/MAP_POPULATE.
- Robustness, build session start (2026-12-20 00:00-00:10): a PATH that
  cannot be opened answers io_error per statement (exit 0, as SPEC);
  a commit that cannot be written (disk full) changes nothing (Db
  reopened from the file); embed() splits [CLS]/[MASK]/... written in
  the text as HF tokenizers; tools probe_disk_full.py,
  probe_crash_branch.py (kills on a branch: 0 problems).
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

## Next (at most 10)
1. SQL not done (SQLite has it, SPEC does not list it): COLLATE NOCASE
   (column collations are parsed and ignored: silent BINARY), RETURNING,
   ON CONFLICT upsert, views, TEMP tables, printf/format, date/time and
   JSON functions, math functions (sqrt, pow, ...), char/unicode/concat.
2. Row order vs SQLite's planner, left: automatic covering indexes order
   ties by their extra columns; several covering indexes; IN lists on
   inner join levels (probe_join_order ~18 of 240 differ in order).
3. FTS5: `NEAR`/`^` inside NOT/OR (not in SPEC; probe_fts_topk 0-2 per 600).
4. embed: first embed() ~15 ms = tokenizer (4.4 ms, own thread) || tile
   packing (7-10 ms, memory-bound); a tile cache file was rejected (size
   checks count PATH-* files). Ideas: int8 Q/K/O (EXPERIMENTS).
5. Lookups: IN (SELECT …) index lookups; UPDATE … SET id = id + 1000 WHERE
   a > 0 (index on a): SQLite can hit a UNIQUE error midway, minidb not.
6. Joins: hash join when the inner level has no index; EXPLAIN QUERY
   PLAN lists one flat list (no subquery tree / parent ids).
7. Vector search: int8/4-bit copies and ivf lists are rebuilt after
   reopening (start + first vector query on 200k x 384: 0.38 s, of which
   the table load 0.19 s): persist them?
8. Tokenizer gap left: no canonical reordering after NFD.
9. Stage 5 leftovers: partial (WHERE) and expression indexes.
10. Branches in files: every branch is loaded at open (lazy on first USE).

## Parked (tried 3 times)

## Disputed tests
- Not a test: SPEC "SQL behaviour" says a REAL turned into text uses the
  shortest digits that read back; the tests are "generated from real
  SQLite" 3.52+ (they expect (0.1 + 0.2) || '' = 0.30000000000000004,
  which older SQLite prints as 0.3), and 3.52+ prints 15 digits if they
  read back, else 17 (1/3.0 -> 0.33333333333333332). minidb follows real
  SQLite since 2026-12-19.

## Reflection (latest only; older ones in docs/history.md)
2026-12-20 08:40 UTC, reflection 22 (16 commits after reflection 21;
build session).
- Deep checks: full checking run 2579/2579, fuzzer 600 s (13885 runs, 0
  problems), fuzz_file 150 damaged files (0), probe_crash_branch 12 kill
  rounds (0), test_all_methods 16 methods all 648/648.
- Gains: one-sync commits (single_inserts -27%), first embed() (minilm
  -10%, potion -60%), robustness (disk full, unopenable paths). Waste:
  three measured no-gain tries (GELU rcp14, IVF gather prefetch, THP).
- Recurring/design: this machine is memory-bandwidth bound (~10 GB/s
  copy on 2 cores): weight packing, the IVF gather and far vector queries
  all sit at the DRAM limit, so gains now come from reading fewer bytes
  (residual 4-bit codes, PCA-ordered early stop), not from more compute.
- Hybrid parts (200k docs, 30 queries, one process): full 9.7 ms =
  vector top-50 ~7 ms (far queries read every int8 code) + embed 1 ms +
  keyword 0.3 ms + join ~1 ms.
- Trend (perf/results.csv, 2.30 GHz full runs): nothing slower; hybrid
  0.28-0.42 s and pk_lookup 0.17-0.30 s are noise.
- Next 10 iterations: 1. hidden-test probes for stages 8-10 (snippet()
  and porter are not in SPEC: left out); 2. fused argmax in the IVF
  build; 3. load_rows parsing (lexer 17%, reader 8%, strtod 14%);
  4. exploration from 2026-12-21 00:05 UTC: residual 4-bit codes;
  5. docs at the end of each run.
