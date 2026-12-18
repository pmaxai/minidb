# Progress
Updated: 2026-12-18 18:00 CET

## Session
Focus: build | since: 2026-12-18 17:51 CET | next in rotation: speed
Experiment in progress: none

## Status
stage1 507/507 | stage2 563/563 | stage3 329/335 | stage4 50/307 | stage5 142/432 | stage6 63/288 | full run 1654/2432 | checking build: no errors
Benchmarks: not run yet (machine: 2 cores, Intel Xeon @ 2.30GHz)

## Current task
Reflection is due (10 commits): deep checks, write tools/fuzz.sh, then the
Reflection section. After that: stage 3 leftovers.

## Done (latest 10, newest first)
- Refactor: parser.c split into parse_expr.c (expressions) and parser.c
  (statements) with parse_int.h; results identical (1654/2432).
- Stage 3: read_vectors('file', dims) table function (temporary Table,
  freed after the statement); FROM accepts an optional table alias.
- Stage 3 basics (src/vector.c): VECTOR(n) columns (JSON text converted,
  dims checked), vector(), vec_distance_cosine/l2 (scalar f64), vec_dims,
  vec_to_json. Exact search works via ORDER BY + LIMIT (full sort, slow).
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
1. Stage 3 leftovers (6): CREATE/DROP VECTOR INDEX (first method: flat =
   exact scan), minidb_methods virtual table. Then INSERT … SELECT.
2. ORDER BY … LIMIT k: top-k heap instead of full sort (big win for search).
2. round(): SQLite decides ties on decimal digits; ours on binary (TODO in
   functions.c).
3. exec.c is growing: move SELECT into select.c (scan → filter → group →
   project → distinct → sort → limit) before adding joins (stage 4).
4. exec.c is ~750 lines: move SELECT (binding, collector, grouping) into
   select.c before stage 4 joins.
5. Stage 3 design: vector column storage (see docs/ARCHITECTURE.md).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
