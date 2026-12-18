# Progress
Updated: 2026-12-18 18:00 CET

## Session
Focus: build | since: 2026-12-18 17:51 CET | next in rotation: speed
Experiment in progress: none

## Status
stage1 275/507 | stage2 52/563 | stage3 13/335 | stage4 0/307 | stage5 47/432 | stage6 22/288 | quick run 98/613 | checking build: no errors
Benchmarks: not run yet (machine: 2 cores, Intel Xeon @ 2.30GHz)

## Current task
First session, step 1-3 of "First session only" in AGENTS.md:
skeleton (done), foundations with unit tests, docs/ARCHITECTURE.md.

## Done (latest 10, newest first)
- Skeleton: build.sh (fast/check/unit), statement reader, tokenizer, Pratt
  expression parser, evaluator for SELECT without FROM, --json output.

## Next (at most 10)
1. Unit tests for arena, Vec, hashmap, strbuf in unittests/ (`./build.sh unit`).
2. docs/ARCHITECTURE.md (first version).
3. Stage 1: catalog + in-memory tables (CREATE/DROP TABLE, INSERT, SELECT FROM
   with WHERE/LIMIT/OFFSET), column affinity on insert.
4. Stage 1: remaining expression gaps (check failures in tests/stage1/expressions_*).
5. Stage 2: ORDER BY, DISTINCT, GROUP BY, aggregates, scalar functions.

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
