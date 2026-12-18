# Progress
Updated: 2026-12-18 21:59 CET

## Session
Focus: build | since: 2026-12-18 17:51 CET | next in rotation: speed
Experiment in progress: none

## Status
stage1 507/507 | stage2 563/563 | stage3 335/335 | stage4 307/307 | stage5 432/432 | stage6 288/288 | full run 2432/2432 | checking build: no errors
Benchmarks: not run yet (machine: 2 cores, Intel Xeon @ 2.30GHz)
Storage timing (2026-12-18, same machine): 100k-row table create+fill
0.25 s; reopen + count 13 ms; single-row autocommit INSERT/UPDATE into it
~2.3 ms each with change sets (was ~20 ms with full rebuild).

## Current task
Differential testing against SQLite (tools/difftest.py now also covers
joins, ORDER BY/LIMIT/OFFSET, subqueries, set operations, UPDATE/DELETE/
INSERT…SELECT). 150 seeds × 120 statements: 6 differences, all REAL→TEXT
digits (SQLite 3.53 prints 17 digits when 15 do not round-trip; SPEC
"SQL behaviour" asks for the shortest round-trip digits, so ours is
right; difftest canonicalises such texts, but length()/substr() of them
still differ). Next: `WITH … INSERT/UPDATE/DELETE` (syntax error today),
then extend difftest (CTEs, NULL-heavy data, more functions).
Known: UPDATE outcome with UNIQUE clashes depends on row visit order;
SQLite visits in index order when WHERE uses an index, we in rowid order.
Reflection 4 is due after 1 more commit (9 since reflection 3).

## Done (latest 10, newest first)
- UNIQUE/PK checks (constraint.c): a statement-scope hash (KeyHash) of
  all key values and rowids when a statement has 16+ new rows (40k-row
  insert into a UNIQUE column 4.47 s → 0.09 s); clashes reported in
  SQLite's order (rowid, then the newest key first), which fixed wrong
  constraint names in errors. unittests/sql/unique_order.sql.
- Bare columns in aggregates take SQLite 3.53's row: the group's first
  row, or the row where the last min()/max() last changed (NULL rows load
  until a non-NULL); scalar min() ties take the later argument.
  unittests/sql/bare_columns.sql.
- tools/difftest.py (random queries vs Python sqlite3 3.53.1): 223 → 2
  differences of 3000 by adding quote(), abs(text/blob) → REAL, sum()
  REAL when an input is not INTEGER after NUMERIC affinity, CAST(real or
  int AS NUMERIC) = no-op, and a IN (x, y) giving list values no
  affinity (only the left side's affinity applies, as in SQLite).
- Stage 5 UPDATE OR IGNORE/REPLACE (ABORT/FAIL/ROLLBACK = ABORT). UPDATE
  now checks rows one by one like SQLite (Cons.src_rows: row i sees the
  new values of earlier rows and the old values of later ones), so a
  UNIQUE swap (SET a = 3 - a) fails as in SQLite. 14 cases match Python
  sqlite3 (rows, ok, changes); unittests/sql/update_or.sql.
- Stage 5 ALTER TABLE RENAME [COLUMN] a TO b (CHECK texts rewritten via the
  lexer) and DROP [COLUMN] a (src/alter_col.c): refused like SQLite for
  the only column, PK/UNIQUE columns, indexed columns (plain, unique,
  vector) and CHECKs naming it with other columns; a CHECK naming only it
  is dropped with it. 24 statements match Python sqlite3 3.53.1. New SQL
  regression tests: unittests/sql/*.sql + .expected, run by
  tools/sql_regress.sh [BIN].
- Stage 6 change sets (store.c): per committed tree a snapshot of its
  Row pointers (sorted by rowid, holding refs); commit diffs a dirty table
  against it → insert/replace/delete changes, applied copy-on-write to the
  old tree when ≤ n/4+16, else full rebuild. Tables are kept sorted by
  rowid at commit. 99 single-row statements on 100k rows: 1.98 s → 0.25 s;
  file 7.3 MB → 3.7 MB. Random file-vs-memory check (150 seeds, checking
  build): 0 mismatches.
- Stage 6 at 100% (117 -> 288): src/store.c wires pager/btree/codec in.
  Catalog record (rowid 1 of the catalog tree = pager root): tables
  (columns, decl types, NOT NULL, DEFAULT/CHECK texts, ipk, last_rowid,
  keys, plain indexes, row-tree root) + vector index defs (vindex_encode/
  decode). Open loads all rows (bt_scan with mark, then pager_load_done).
  db_execute commits after every successful non-SELECT statement outside
  a transaction and at COMMIT; output lines are held until out_flush
  (after the commit). Commit failure → io_error.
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

## Next (at most 10)
1. Stage 5 leftovers: partial (WHERE) and expression indexes.
1b. UNIQUE checks: bulk statements now hash (O(n)), but each small
   statement still scans the table once (O(rows)); a persistent hash
   index per key, shared with CREATE UNIQUE INDEX, would fix it; also
   rowid lookups for WHERE id = ….
1c. `WITH … INSERT/UPDATE/DELETE` is a syntax error (SQLite allows it).
2. Speed groundwork: ORDER BY … LIMIT k with a top-k heap; first
   `tests/bench.py` run into perf/results.csv.
3. round(): SQLite decides ties on decimal digits; ours on binary (TODO in
   functions.c).
4. Stage 6: commit writes the catalog record every time (fine while
   small); a commit that fails leaves tables dirty (retried next commit).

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
