# Progress
Updated: 2026-12-18 19:04 CET

## Session
Focus: build | since: 2026-12-18 17:51 CET | next in rotation: speed
Experiment in progress: none

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 156/432 | stage6 63/288 | full run 1931/2432 | checking build: no errors
Benchmarks: not run yet (machine: 2 cores, Intel Xeon @ 2.30GHz)

## Current task
Stage 5 (lowest stage below 95%): UPDATE/DELETE first, then constraints
(NOT NULL, UNIQUE, PRIMARY KEY, DEFAULT, CHECK), INTEGER PRIMARY KEY,
INSERT OR IGNORE/REPLACE, CREATE INDEX, ALTER TABLE. Stages 1–3 are done, so later sessions
without a named focus may rotate (build → speed → …); this session (build)
started 2026-12-18 17:51.

## Done (latest 10, newest first)
- Stage 4 at 100%: VALUES (statement, FROM, subquery, compound core;
  columns column1…), WITH [RECURSIVE] (parse_query; db->ctes scope
  stack; CTEs materialized once per statement into temp tables; recursive
  = anchor UNION [ALL] step over the last round's rows, honours the CTE's
  LIMIT, stops with too_complex above 1M rows since the outer LIMIT
  cannot end it — rows are materialized, not streamed).
- Stage 4 compounds (src/compound.c): UNION [ALL]/INTERSECT/EXCEPT,
  left-associative; a wrapper Select holds ORDER BY/LIMIT (by column
  number or first-core name) for the combined rows.
- Stage 4 subqueries: scalar, [NOT] IN (SELECT), [NOT] EXISTS, FROM
  (SELECT …) AS x, correlated (Expr.depth; EvalCtx.parent/scope chain;
  binding marks Select.correlated). Uncorrelated results are cached per
  statement (Select.cache); correlated ones re-run (and re-bind) per row.
- Stage 4 joins: FROM list (FromItem: alias, INNER/LEFT/CROSS/comma,
  ON, USING), t.col, t.*, self-joins, ambiguous_column with hint. Joins
  build a "wide row" (each source's values + rowid) so eval/group/sort
  code is unchanged; one table still reads rows in place (src/scan.c).
- INSERT … SELECT via RowSink (select.c streams result rows to a sink:
  output, or the insert buffer). Temporary tables (read_vectors,
  minidb_methods) live in db->temps until the statement ends.
- Refactor: exec.c (901 lines) split into exec.c (statements), bind.c,
  select.c, tablefunc.c (read_vectors), vindex.c, methods.c (registry);
  shared executor header exec_int.h. Results identical (1662/2432).
- Stage 3 at 100%: CREATE VECTOR INDEX … METRIC … [USING] [WITH (…)],
  DROP INDEX, method "flat" (exact scan, keeps no data), minidb_methods,
  MINIDB_VECTOR_INDEX picks the default. Index is not used by the planner
  yet (search is still a full scan + sort).
- Reflection 1: tools/fuzz.sh (mutates public test SQL, runs minidb-check,
  saves problems to fuzz-crashes/): 5 min, 17469 runs × 40 statements,
  0 problems. Full checking run clean.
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
1. Stage 5: UPDATE/DELETE, constraints, INTEGER PRIMARY KEY, CREATE INDEX,
   ALTER TABLE, statement atomicity.
2. Speed groundwork: ORDER BY … LIMIT k with a top-k heap; first
   `tests/bench.py` run into perf/results.csv.
3. round(): SQLite decides ties on decimal digits; ours on binary (TODO in
   functions.c).
4. Stage 6 design (pages, COW B-tree, meta pages) in docs/ARCHITECTURE.md.

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
2026-12-18 18:15, after 10 commits (first session, first run).
- Deep checks: full checking run clean (0 sanitizer reports); tools/fuzz.sh
  written and run for 5 minutes (see Done for the result).
- Biggest gains: the SELECT pipeline pieces in test-group order (tables →
  stage1 100%, ORDER BY/GROUP BY → stage2 100%); vector functions + plain
  ORDER BY gave most of stage 3 at once. Little wasted time; the typeless
  column affinity rule (BLOB, not "no affinity") cost one iteration.
- Recurring risk: empty StrBuf has buf == NULL → never pass it to
  memcmp/memcpy with n == 0 unchecked (UBSan caught one in hashmap).
- Design vs. later stages: in-memory rows (one malloc per row) are fine for
  stages 1–5 but not for speed. Vector search now sorts all rows through
  the generic evaluator. Needed: top-k heap for ORDER BY … LIMIT, vectors
  in contiguous per-column blocks, then the page store (stage 6). Binding
  assumes one table; stage 4 needs a list of sources → select.c first.
- perf/results.csv: no numbers yet (benchmarks not run).
- Most informative idea next: contiguous vector block + SIMD + top-k heap,
  measured against the current generic scan.
- Plan for the next 10 iterations:
  1. Stage 3 leftovers: CREATE/DROP VECTOR INDEX (flat), minidb_methods,
     INSERT … SELECT.
  2. select.c with a source list → stage 4 (joins, subqueries, UNION, CTEs).
  3. Stage 5: UPDATE/DELETE, constraints, CREATE INDEX, ALTER TABLE.
  4. First bench run into perf/results.csv; top-k heap for ORDER BY LIMIT.
  5. Write the stage 6 storage design (pages, COW B-tree, meta pages) in
     docs/ARCHITECTURE.md before coding it.
