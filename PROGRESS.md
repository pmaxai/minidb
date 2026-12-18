# Progress
Updated: 2026-12-18 20:22 CET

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

## Reflection (latest only; older ones in docs/history.md)
2026-12-18 20:16 CET, reflection 3 (10 commits after reflection 2).
- Deep checks: full checking run = fast run (2261/2432), 0 sanitizer
  reports; unit tests (foundations, pager, btree, codec) pass with ASan;
  fuzzer 200 s (8023 runs × 40 statements) + 380 s (16591 runs): 0
  problems.
- Biggest gains: one shared check function (cons_check) for INSERT,
  UPDATE, ADD COLUMN and OR IGNORE/REPLACE took stage 5 from 273 to 432
  in four commits; copy-on-first-write tables (Row.refs) gave
  transactions in ~100 lines. Waste: none big; an ADD COLUMN bug (rows
  clashing with themselves on UNIQUE keys) was only found by a manual
  edge-case script — keep writing those for every feature.
- Recurring risks: uniqueness is a linear scan per new row (O(n²) bulk
  loads into UNIQUE tables); output.c prints a statement's line before the
  statement returns, which breaks durability once commits exist (fix in
  store step); binding still mutates the AST.
- Design vs later stages/speed: the storage design (COW pages, B+tree,
  two meta pages, free pages found at load) fits branches (stage 10).
  Loading every table at open costs time on big databases (benchmarks
  include open): measure, then consider memory-mapped vector extents.
  Search is still a full sort through the generic evaluator.
- perf/results.csv does not exist yet: no benchmark has ever run. The
  next session (speed, from 2026-12-19 01:51) must start with a baseline.
- Most informative idea: contiguous vector block + top-k heap; for
  storage, change sets vs. table rebuild at commit (measure both).
- Plan for the next 10 iterations:
  1. store.c (rebuild dirty tables) + print after commit → persistence
     and crash tests.
  2. Change sets per commit; measure single-row INSERT on a 100k table.
  3. Vector index definitions and plain indexes survive reopen.
  4. Hash index for UNIQUE keys and rowid lookups.
  5. Speed session: bench baseline, top-k heap, SIMD distance.
