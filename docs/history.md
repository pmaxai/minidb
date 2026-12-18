# History

Older reflections from PROGRESS.md, newest first.

## Reflection 1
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

## Done items moved out of PROGRESS.md (2026-12-18)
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
