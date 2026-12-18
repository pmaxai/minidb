# Progress
Updated: 2026-12-18 18:00 CET

## Session
Focus: build | since: 2026-12-18 17:51 CET | next in rotation: speed
Experiment in progress: none

## Status
stage1 507/507 | stage2 563/563 | stage3 20/335 | stage4 50/307 | stage5 142/432 | stage6 63/288 | full run 1345/2432 | checking build: no errors
Benchmarks: not run yet (machine: 2 cores, Intel Xeon @ 2.30GHz)

## Current task
Stage 3: VECTOR(n) type, vector(), vec_distance_*, vec_dims, vec_to_json.

## Done (latest 10, newest first)
- Stage 2 at 100%: comparison affinity (typeless column = BLOB, not "no
  affinity"), result aliases usable in WHERE/GROUP BY/HAVING, replace() NULL
  order.
- Stage 2: GROUP BY/HAVING and aggregates (src/aggregate.c), grouped and
  buffered SELECT share a Collector (sort/distinct/limit) in exec.c.
  Fixed UB: memcmp(NULL, ...) for the empty hash key (unit test added).
- Stage 2: ORDER BY (expr, alias, column number, NULLS FIRST/LAST, stable
  merge sort) and DISTINCT (hash of serialized row) in exec.c.
- Stage 2 expressions: IN list, BETWEEN, LIKE/GLOB (+ESCAPE), CASE, CAST,
  NOT variants; scalar functions (abs … hex, multi-arg min/max) in
  functions.c; UTF-8 helpers in textutil.c.
- Stage 1 complete: in-memory catalog/tables (src/catalog.c), CREATE/DROP
  TABLE, INSERT VALUES (atomic), SELECT FROM/WHERE/LIMIT/OFFSET, affinity on
  store and in comparisons.
- Foundations + unit tests (`./build.sh unit`), docs/ARCHITECTURE.md.
- Skeleton: build.sh (fast/check/unit), statement reader, tokenizer, Pratt
  expression parser, evaluator for SELECT without FROM, --json output.

## Next (at most 10)
1. Stage 3 basics: VECTOR(n) column type + affinity conversion of JSON
   text, vector(), distance functions (64-bit math), vec_dims, vec_to_json,
   typeof = 'vector', vector_dimension_mismatch.
2. round(): SQLite decides ties on decimal digits; ours on binary (TODO in
   functions.c).
3. exec.c is growing: move SELECT into select.c (scan → filter → group →
   project → distinct → sort → limit) before adding joins (stage 4).
4. Split parser.c (622 lines) into parse_expr.c and parse_stmt.c before it
   passes 800.
5. Stage 3 design: vector column storage (see docs/ARCHITECTURE.md).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
