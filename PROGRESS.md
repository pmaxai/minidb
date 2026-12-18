# Progress
Updated: 2026-12-18 21:42 UTC

## Session
Focus: build | since: 2026-12-18 16:51 UTC | next: explore from 2026-12-19 16:51 UTC
Experiment in progress: none
Last run: unfinished: run in progress (set at the end of the run)

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | full run 2432/2432 | checking build: no errors
(No public tests for stages 7–10; stage 7 is being built against SPEC.)
Benchmarks (quick, 2026-12-18 21:40 UTC, machine: 2 cores, Intel Xeon @ 2.10GHz):
vec_exact 0.032 s (5 q) | vec_index_query 0.151 s (30 q, recall 1.0, flat) |
vec_filter50 0.053 s | vec_filter1 0.013 s | load_rows 0.15 s | pk_lookup 11.0 s
(5000 q, full scan each) | index_lookup 11.9 s | range 0.77 s | join3 timeout
(>60 s) | group_by not run (process gone after join3) | single_inserts 0.13 s |
open_query 0.023 s | embed_*: setup needs generated columns | keyword/hybrid: stage 8.
Baseline of the first run (perf/results.csv): vec_exact 5.04 s (vector('…') was
parsed for every row).

## Current task
Stage 7, in this order: generated columns (GENERATED ALWAYS AS (expr)
STORED, recomputed on UPDATE, `generated_column` error on direct writes,
kept in the file's catalog record) → embed benchmarks can run; then the
model + fingerprint stored with embed() generated columns (model_changed);
then the BERT encoder for minilm (weights → f32, attention, GELU, mean
pooling, normalize; max 256 tokens with [CLS]/[SEP]).

## Done (latest 10, newest first)
- ORDER BY … LIMIT: top-k heap in the select Collector (ties by arrival =
  stable sort); vec_exact 0.060 → 0.032 s. unittests/sql/topk.sql.
- embed(text [, model [, purpose]]) for static models (potion): tokens
  without [UNK], cut at 512, mean of rows, normalized; tools/embedref.py
  (numpy reference): min cosine 1.0000000 on 600 random texts. minilm
  (transformer) gives internal_error "can't compute vectors yet".
- Unicode tables (tools/gen_unicode.py → src/unicode_data.c: classes,
  full lowercase, canonical decomposition; Hangul in code) and WordPiece
  tokenizer from tokenizer.json (src/tokenizer.c). tools/tokdiff.py: 0 of
  6000 random texts differ from a Python reference (both vocabularies).
- Models folder (MINIDB_MODELS or models/ next to the program), JSON
  reader (src/json.c), safetensors reader (F32/F16/BF16, mmap),
  minidb_models (kind/dims/max_tokens from files, fingerprint = 64-bit
  hash of the weights file, 40 ms for both models).
- Distance area: avx2_f64 (AVX2+FMA, f64 accumulators) default when the
  CPU has it, scalar_f64 kept; tools/test_all_methods.sh.
- Calls with constant arguments computed once per statement (bind marks
  Expr.konst, Expr.cache); vec_exact 5.19 → 0.076 s.
- Function name/argument count checked at bind time.
- INSERT … DEFAULT VALUES; integer arguments like sqlite3_value_int64;
  round() like SQLite.

## Next (at most 10)
1. Generated columns (see Current task).
2. pk_lookup/index_lookup: rowid binary search for WHERE ipk = … and
   using CREATE INDEX for equality (11 s for 5000 lookups today).
3. join3 times out: index nested loop or hash join on equality ON.
4. Exact search: query norm once per query, stored norms, f32 SIMD scan
   with f64 re-score of the top k, contiguous vector block.
5. Stage 5 leftovers: partial (WHERE) and expression indexes.
6. Tokenizer gaps: added tokens written in the text ("[CLS]") are not
   matched as specials; no canonical reordering after NFD.
7. RETURNING, UPDATE … FROM (SQLite features agents use; not in SPEC).
8. Stage 6: commit writes the catalog record every time; a failed commit
   leaves tables dirty (retried next commit).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
2026-12-18 22:05 CET, reflection 4 (10 commits after reflection 3).
- Deep checks: full checking run 2432/2432, 0 sanitizer reports; fuzzer
  540 s (40840 runs × 40 statements): 0 problems.
- Biggest gains: storage wired in (stage 6 117 → 288), change sets;
  tools/difftest.py keeps finding real SQLite differences.
- Recurring: SQLite behaviours that depend on visit order; probe each
  against Python sqlite3.
- Plan: stage 7 (models, tokenizer, embed, generated columns, BERT), then
  search speed (top-k, contiguous vectors, SIMD), lookups by key.
- Reflection 5 is due now (10+ commits since reflection 4).
