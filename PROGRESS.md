# Progress
Updated: 2026-12-18 20:16 CET

## Session
Focus: build | since: 2026-12-18 17:51 CET | next in rotation: speed
Experiment in progress: none

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 117/288 | full run 2261/2432 | checking build: no errors
Benchmarks: not run yet (machine: 2 cores, Intel Xeon @ 2.30GHz)

## Current task
Stage 6 (40.6%): the file, following docs/STORAGE.md. Built and
unit-tested, not wired in: src/pager.c, src/btree.c, src/codec.c.
Next: src/store.c, first version (plan worked out 2026-12-18):
- Catalog = one blob at rowid 1 of a catalog B+tree (pager root): per
  table name, columns (name, decl_type, not_null, default_sql), ipk,
  last_rowid, row-tree root, keys, indexes, checks; then vector index
  defs (needs a vindex_add(db, name, table, col, l2, method) helper).
- Rows: codec values; load = bt_scan(root, mark) → row_new; then
  pager_load_done.
- Dirty tracking: Table.dirty set in table_for_write (every change goes
  through it) and for new tables; db->schema_dirty for DROP TABLE and
  vector index changes. First version rebuilds a dirty table's tree
  (bt_apply over all rows into a new tree); old roots not in the new
  catalog are bt_free'd by set difference (covers DROP and txn copies).
  Change sets (only changed rowids) come right after.
- Commit after every successful statement outside a transaction and at
  COMMIT (skip when nothing is dirty). IMPORTANT: output.c flushes the
  JSON line inside out_changes/out_end_rows; for durability the line must
  be printed after the commit → move flush_line into db_execute.
- Stage-6 failures to watch: persistence_*, many_pages, crash_*.

## Done (latest 10, newest first)
- Stage 6 storage design (docs/STORAGE.md), the pager (src/pager.c:
  4096-byte pages, two FNV-checksummed meta pages, newest valid wins) and
  the COW B+tree (src/btree.c), both unit-tested, not wired in yet.
- Stage 6 BEGIN [DEFERRED|IMMEDIATE|EXCLUSIVE] [TRANSACTION], COMMIT/END,
  ROLLBACK in memory (src/txn.c): catalog map saved at BEGIN; a table is
  copied before its first change (rows shared via Row.refs, schema deep
  copied); vector indexes copied at BEGIN; input ending in a transaction
  rolls it back. Also fixed: ADD COLUMN on a table with UNIQUE keys
  clashed each row with itself.
- Stage 5 at 100%: ALTER TABLE ADD [COLUMN] (src/alter.c: constant
  DEFAULT only, no PK/UNIQUE, NOT NULL needs a default when rows exist,
  CHECK verified on existing rows, rows rebuilt) and RENAME TO (vector
  indexes follow). RENAME COLUMN / DROP COLUMN not done.
- Stage 5 CREATE [UNIQUE] INDEX [IF NOT EXISTS] (src/index.c): unique
  index = named enforced key in Table.keys (existing rows checked by
  sorting); plain index only recorded in Table.indexes (planner does not
  use indexes yet). One namespace with vector indexes; DROP INDEX drops
  either kind.
- Stage 5 INSERT OR IGNORE/REPLACE, REPLACE INTO (OR ABORT/FAIL/ROLLBACK
  act as ABORT): cons_check marks dropped new rows (skip) and older rows
  a REPLACE deletes (gone); REPLACE fills NULL into NOT NULL with the
  DEFAULT. changes = rows inserted (SQLite counts replaced new rows too).
- Stage 5 constraints (src/constraint.c): column/table PRIMARY KEY,
  UNIQUE, NOT NULL, DEFAULT, CHECK parsed (texts of DEFAULT/CHECK stored
  in the Table, re-parsed and bound once per statement); INTEGER PRIMARY
  KEY = rowid alias (Table.ipk; NULL → largest+1; non-integer →
  datatype_mismatch). INSERT/UPDATE check all new rows before storing.
  Uniqueness = linear scan (skipped when the rowid is above every rowid
  so far and there are no other keys). INSERT … WITH … SELECT parses.
  200k-row INSERT…SELECT into an IPK table: 0.55 s.
- Stage 5: UPDATE … SET … [WHERE] and DELETE FROM … [WHERE] (exec.c):
  all new values computed from the old rows, new row blocks built, then
  swapped (a failure changes nothing); DELETE resets last_rowid to the
  largest remaining rowid (SQLite reuses it). Fuzzer 150 s: 0 problems.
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

## Next (at most 10)
0. Reflection 3 is due after one more commit (this commit is the 10th
   since reflection 2).
1. Stage 5 leftovers: UPDATE OR …, ALTER TABLE RENAME COLUMN / DROP
   COLUMN, partial (WHERE) and expression indexes.
1b. UNIQUE keys use a linear scan per new row (O(n²) bulk loads into
   tables with UNIQUE columns): a persistent hash index per key, shared
   with CREATE UNIQUE INDEX, would fix it; also rowid lookups for
   WHERE id = ….
2. Speed groundwork: ORDER BY … LIMIT k with a top-k heap; first
   `tests/bench.py` run into perf/results.csv.
3. round(): SQLite decides ties on decimal digits; ours on binary (TODO in
   functions.c).
4. Stage 6 design (pages, COW B-tree, meta pages) in docs/ARCHITECTURE.md.

## Parked (tried 3 times)

## Disputed tests

Fuzzer 2026-12-18 20:12 after the stage 5/6 parser changes: 200 s, 8023
runs × 40 statements, 0 problems.

## Reflection (latest only; older ones in docs/history.md)
2026-12-18 19:15 CET, reflection 2 (10 commits after reflection 1).
- Deep checks: full checking run clean (0 sanitizer reports); fuzzer
  150 s (7549 runs) and 8 min (24545 runs × 40 statements) after the
  parser grew: 0 problem inputs.
- Biggest gains: the RowSink interface (a SELECT pushes rows to any
  consumer) unlocked INSERT … SELECT, subqueries, compounds, FROM
  subqueries and CTEs; the "wide row" join design left eval/group/sort
  untouched. Stage 4 went 50 → 307/307 in five commits. Nothing wasted;
  the exec.c split paid for itself at once.
- Recurring risk: binding mutates the AST (e->name, alias copies, USING
  turned into ON) and correlated subqueries re-bind per outer row. It
  works (bind is idempotent) but is fragile; a bound plan separate from
  the AST would fix it and also speed up correlated subqueries.
- Design vs later stages/speed: rows are malloc'd blocks in a Vec, joins
  are nested loops, CTEs are materialized (outer LIMIT cannot stop a
  recursion; capped at 1M rows), vector search still sorts every row
  through the generic evaluator. Stage 6 (page store) must keep the
  table API (scan/insert/replace/delete by row) so these stay unchanged.
- perf/results.csv: still empty. bench.py can now load data (INSERT …
  SELECT from read_vectors works), so the next speed session can start.
- Most informative idea: contiguous vector block + top-k heap for
  ORDER BY vec_distance(…) LIMIT k, measured against today's full sort.
- Plan for the next 10 iterations:
  1. Stage 5 constraints: NOT NULL, UNIQUE, PRIMARY KEY, DEFAULT, CHECK,
     INTEGER PRIMARY KEY (rowid alias), INSERT OR IGNORE/REPLACE.
  2. Stage 5: CREATE [UNIQUE] INDEX (enforces uniqueness; later used for
     lookups), ALTER TABLE ADD COLUMN / RENAME TO.
  3. Top-k heap for ORDER BY … LIMIT k; first bench baseline.
  4. Stage 6 design in docs/ARCHITECTURE.md, then file + transactions.
  5. Bound plan separate from the AST (bind once per statement).
