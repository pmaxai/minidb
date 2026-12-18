# Progress
Updated: 2026-12-18 22:01 CET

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
still differ). Next: extend difftest (CTEs, NULL-heavy data, more
functions, ALTER/constraints), fix what it finds; `x IN tablename`.
Known: UPDATE outcome with UNIQUE clashes depends on row visit order;
SQLite visits in index order when WHERE uses an index, we in rowid order.
Reflection 5 is due after 10 more commits (0 since reflection 4).

## Done (latest 10, newest first)
- `WITH … INSERT/REPLACE/UPDATE/DELETE` (Stmt.ctes pushed on db->ctes
  for the statement); subqueries in INSERT … VALUES (rows all evaluated
  before any is stored, like SQLite). unittests/sql/with_dml.sql.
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

## Next (at most 10)
1. Stage 5 leftovers: partial (WHERE) and expression indexes.
1b. UNIQUE checks: bulk statements now hash (O(n)), but each small
   statement still scans the table once (O(rows)); a persistent hash
   index per key, shared with CREATE UNIQUE INDEX, would fix it; also
   rowid lookups for WHERE id = ….
1c. `x IN tablename` (SQLite shorthand for IN (SELECT * FROM t)) is a
   syntax error.
2. Speed groundwork: ORDER BY … LIMIT k with a top-k heap; first
   `tests/bench.py` run into perf/results.csv.
3. round(): SQLite decides ties on decimal digits; ours on binary (TODO in
   functions.c).
4. Stage 6: commit writes the catalog record every time (fine while
   small); a commit that fails leaves tables dirty (retried next commit).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
2026-12-18 22:05 CET, reflection 4 (10 commits after reflection 3).
- Deep checks: full checking run 2432/2432, 0 sanitizer reports; SQL
  regression files (5) pass in the checking build; fuzzer 540 s: see
  "Fuzz" line below.
- Biggest gains: wiring storage in (stage 6 117 → 288) and change sets
  (commit 8× faster); tools/difftest.py found ~220 SQLite differences in
  one pass and keeps finding real ones (bare columns, min() ties, wrong
  constraint named in errors). Waste: time spent on SQLite's 17-digit REAL
  text, which SPEC overrides (shortest round-trip digits).
- Recurring: SQLite behaviours that depend on visit order (bare columns,
  which constraint fails first, UPDATE with UNIQUE clashes — SQLite walks
  an index when WHERE uses one). Write probes against Python sqlite3 for
  every such feature; keep adding them to difftest.
- Design vs later stages/speed: stages 1–6 pass, so the next build
  session starts stage 7 (text models). tests/stage7/ (reference vectors)
  is not in the repository yet, and torch is not installed, so minilm can
  only be checked against the references once they arrive; potion
  (static averaging) can be built and sanity-checked first. Search is
  still a full sort through the generic evaluator; perf/results.csv does
  not exist (no benchmark run yet).
- Most informative idea: top-k heap + contiguous vector block (search
  speed), measured in the speed session that starts 2026-12-19 01:51.
- Plan for the next 10 iterations:
  1. Speed session: bench baseline into perf/results.csv, then top-k heap
     for ORDER BY … LIMIT, contiguous float block, SIMD distances.
  2. Stage 7: safetensors reader (f32/f16/bf16), models folder discovery
     (MINIDB_MODELS), minidb_models with fingerprint.
  3. Stage 7: Unicode tables from tools/ (unicodedata), WordPiece
     tokenizer driven by tokenizer.json; potion embed().
  4. Stage 7: BERT encoder (minilm) with mean pooling + normalize;
     generated columns.
  5. Persistent hash index for UNIQUE keys and rowid lookups.
