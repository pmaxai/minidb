# Progress
Updated: 2026-12-18 22:12 CET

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
SQLite conformance sweep with tools/difftest.py (queries, joins, CTEs,
DML) and tools/funcdiff.py (scalar functions): both clean except the
SPEC-mandated REAL→TEXT digits (SQLite 3.53 prints 17 digits when 15 do
not round-trip; SPEC "SQL behaviour" wants the shortest round-trip form,
so length()/substr()/hex() of such texts differ — leave them). Next in
this build session (until 2026-12-19 01:51, then speed): RETURNING for
INSERT/UPDATE/DELETE (agents use it; output = a rows line), then
UPDATE … FROM, then Next 1b. Known: UPDATE with UNIQUE clashes depends on
row visit order (SQLite walks an index when WHERE uses one; we rowid order).
Reflection 5 is due after 4 more commits (6 since reflection 4).

## Done (latest 10, newest first)
- INSERT … DEFAULT VALUES. Still missing (all SQLite, none in SPEC's
  lists): RETURNING, UPDATE … FROM, INSERT INTO t AS alias.
- Integer arguments read like sqlite3_value_int64 (value_as_int_arg:
  text by its leading integer, '3.5e1' → 3) in substr(), round(), bit
  operators and the real path of %; substr(X'') = NULL; replace(x, '', z)
  returns text. 24000 random function calls match Python sqlite3
  (tools/funcdiff.py [SEED]). unittests/sql/int_args.sql.
- round(x, n) as SQLite: 26 significant digits of the exact value,
  rounded half away from zero (round(41.55, 1) = 41.5, round(0.125, 2) =
  0.13); 6000 random values match Python sqlite3. `x IN tablename`.
  difftest: CTEs, simple CASE, LEFT JOIN + GROUP BY, more functions.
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

## Next (at most 10)
1. Stage 5 leftovers: partial (WHERE) and expression indexes.
1b. UNIQUE checks: bulk statements now hash (O(n)), but each small
   statement still scans the table once (O(rows)); a persistent hash
   index per key, shared with CREATE UNIQUE INDEX, would fix it; also
   rowid lookups for WHERE id = ….
2. Speed groundwork: ORDER BY … LIMIT k with a top-k heap; first
   `tests/bench.py` run into perf/results.csv.
3. Function name and argument count are checked only when a call is
   evaluated (functions.c call_function, aggregate.c agg_step), so
   `SELECT nosuch(a) FROM empty_table` or `round(1, 2, 3)` over zero rows
   returns [] where SQLite fails at prepare time (no_such_function /
   wrong_argument_count, stage 9). Move both checks into bind.c (check
   every function the evaluator resolves elsewhere: vector, embed, …).
   Found by difftest (300 seeds: 13 differences = 3 of these, 1
   group_concat order through a join, the rest REAL→TEXT digits).
4. Stage 6: commit writes the catalog record every time (fine while
   small); a commit that fails leaves tables dirty (retried next commit).

## Parked (tried 3 times)

## Disputed tests

## Reflection (latest only; older ones in docs/history.md)
2026-12-18 22:05 CET, reflection 4 (10 commits after reflection 3).
- Deep checks: full checking run 2432/2432, 0 sanitizer reports; SQL
  regression files pass in the checking build; fuzzer 540 s (40840 runs
  × 40 statements): 0 problems.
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
