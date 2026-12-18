# Progress
Updated: 2026-12-18 18:00 CET

## Session
Focus: build | since: 2026-12-18 17:51 CET | next in rotation: speed
Experiment in progress: none

## Status
stage1 507/507 | stage2 97/563 | stage3 20/335 | stage4 50/307 | stage5 97/432 | stage6 63/288 | quick run 200/613 | checking build: no errors
Benchmarks: not run yet (machine: 2 cores, Intel Xeon @ 2.30GHz)

## Current task
Stage 2: ORDER BY, DISTINCT, GROUP BY/aggregates, scalar functions.

## Done (latest 10, newest first)
- Stage 1 complete: in-memory catalog/tables (src/catalog.c), CREATE/DROP
  TABLE, INSERT VALUES (atomic), SELECT FROM/WHERE/LIMIT/OFFSET, affinity on
  store and in comparisons.
- Foundations + unit tests (`./build.sh unit`), docs/ARCHITECTURE.md.
- Skeleton: build.sh (fast/check/unit), statement reader, tokenizer, Pratt
  expression parser, evaluator for SELECT without FROM, --json output.

## Next (at most 10)
1. Stage 2: IS NULL/IN/BETWEEN/LIKE/CASE/CAST in the parser+eval.
2. Stage 2: scalar functions (functions.c table), ORDER BY, DISTINCT.
3. Stage 2: GROUP BY/HAVING + aggregates (needs a planner step: split select
   into scan → filter → group → sort → limit).
4. Split parser.c (622 lines) into parse_expr.c and parse_stmt.c before it
   passes 800.
5. Stage 3 design: vector column storage (see docs/ARCHITECTURE.md).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
