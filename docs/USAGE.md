# Using minidb

All examples below were run against `./minidb` and show its real output.

## Command line

```
./minidb [--json] [--branch NAME] [PATH]
./minidb --describe PATH
./minidb --requests [--branch NAME] [PATH]
./minidb serve PATH [--socket FILE] [--listen HOST:PORT] [--max-connections N]
```

- `PATH` is the database file; it is created if missing. Without it the
  database lives in memory and is gone at exit. A `PATH` that cannot be
  used (not a minidb database, a directory, a missing folder) is reported
  on standard error, and every statement then answers `internal_error` with
  that message (the input is still read; exit code 0); with `--branch`
  or `--describe` the program exits with code 1 instead. A statement
  whose changes cannot be written (disk full) answers `internal_error` and
  changes nothing: the session goes on from the file's last commit.
- SQL is read from standard input. Statements end with `;` (a last one
  without `;` runs too) and run as soon as they are read. A failing
  statement does not stop the ones after it. The exit code is 0 whenever
  the input was processed.
- `--branch NAME` starts the session on branch `NAME` (see "Branches").
  An unknown name prints `minidb: --branch NAME: no such branch: …` to
  standard error and exits with code 1.
- `--describe PATH` prints one JSON line describing the database: the
  current branch and the list of branches, the models, and per table (in
  creation order) its
  row count, columns (`name`, `type`, `notnull`, `default` as SQL text,
  `pk`, and for generated columns `generated` with the expression and
  `model` when it calls `embed()`) and indexes (`name`, `columns`,
  `unique`; vector indexes also `"vector": true`, `metric`, `method`).
  A table's indexes (unique, plain and vector ones together) are listed
  in creation order, also after a reopen:

```
$ ./minidb --describe shop.db
{"branch": "main", "branches": ["main"], "models": ["minilm", "potion"], "tables": [{"name": "emp", "rows": 4, "columns": [{"name": "id", "type": "INTEGER", "notnull": false, "default": null, "pk": true}, {"name": "name", "type": "TEXT", "notnull": true, "default": null, "pk": false}, {"name": "dept", "type": "TEXT", "notnull": false, "default": null, "pk": false}, {"name": "salary", "type": "INTEGER", "notnull": false, "default": null, "pk": false}], "indexes": [{"name": "emp_dept", "columns": ["dept"], "unique": false}]}]}
```

  Views are listed after the tables under `"views"` (`name`, `sql`).
- `--requests` reads one JSON request per line instead of SQL text and
  answers each with one `--json` line (see "Requests and parameters").

Without `--json` the output is for people:

```
$ printf "CREATE TABLE t (a INTEGER, b TEXT);\nINSERT INTO t VALUES (1, 'x'), (2, NULL);\nSELECT a, b FROM t;\nSELECT nosuch FROM t;\n" | ./minidb
OK (0 changes)
OK (2 changes)
a | b
1 | x
2 | NULL
Error (no_such_column) at line 4, column 8: no such column: nosuch
  hint: columns of t: a, b
```

## JSON output (`--json`)

One line per statement, written as soon as the statement has ended; a
printed line is committed and on disk. (When `INSERT`, `UPDATE` or
`DELETE` statements outside a transaction wait in the input one after the
other, as in a script, they are made durable together, up to about 2 ms of
them at a time, or 100 ms while they are fewer than 32 (longer ones: each up
to 20 ms and 1 MB), and their lines are written after that; each is still a
transaction of its own. Many small changes in one transaction, or in one
script, therefore take about the same time. While at least eight
statements in a row have each taken less than 0.1 ms and more are waiting,
lines are handed over together, too, 0.3 ms of them at a time. Several
waiting `SELECT`s may run at the same time: "Switchable methods",
`MINIDB_STATEMENTS`.)

```
{"ok": true, "changes": 0}
{"ok": true, "changes": 2}
{"ok": true, "columns": ["id", "name"], "rows": [[1, "Anna"], [2, "Ben"]]}
{"ok": false, "error": {"code": "no_such_column", "message": "no such column: nmae", "line": 4, "column": 8, "hint": "did you mean 'name'? columns of users: id, name, email"}}
```

(from `CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT NOT NULL, email TEXT UNIQUE)`,
an `INSERT` of two rows, `SELECT id, name FROM users ORDER BY id` and `SELECT nmae FROM users`).

Values: INTEGER → `42`, REAL → `2.0` / `1.0e-07` (shortest form that
reads back exactly), TEXT → string, NULL → `null`, BLOB →
`{"blob": "00ff"}`, VECTOR → `{"vector": [0.5, 2]}`. `line` and `column`
count from 1 over the whole input and point at the token where the
problem was found (the statement start for errors found while running:
constraints, and type errors such as a vector of the wrong size, malformed
vector text, `LIMIT 'x'` or an integer overflow).

## SQL

minidb follows SQLite's behaviour (types and affinity, NULL rules,
integer overflow to REAL, comparison and sort order). Two number rules
follow SQLite 3.52+ (the version the tests come from): a REAL turned into
text has the 17 digits SQLite prints, or the short number behind them
(`0.3`, but `(0.1 + 0.2) || ''` is `0.30000000000000004`; a REAL in a row
has only as many digits as it needs); and `sum`/`total`/`avg` add with
error compensation, so ten times `0.1` sums to exactly `1.0`.

```
SELECT CAST(1.0 / 3 AS TEXT), CAST(0.1 AS TEXT);
{"ok": true, "columns": ["CAST(1.0 / 3 AS TEXT)", "CAST(0.1 AS TEXT)"], "rows": [["0.33333333333333332", "0.1"]]}
```

```
CREATE TABLE emp (id INTEGER PRIMARY KEY, name TEXT, dept TEXT, salary INTEGER);
INSERT INTO emp VALUES (1, 'Ann', 'ops', 50), (2, 'Bo', 'dev', 70), (3, 'Cy', 'dev', 60);
CREATE TABLE dev AS SELECT name, salary * 12 AS yearly FROM emp WHERE dept = 'dev';
{"ok": true, "changes": 2}
SELECT sql FROM minidb_schema WHERE name = 'dev';
{"ok": true, "columns": ["sql"], "rows": [["CREATE TABLE dev (name TEXT, yearly)"]]}
SELECT name FROM emp WHERE dept IS DISTINCT FROM 'dev';
{"ok": true, "columns": ["name"], "rows": [["Ann"]]}
```

- Tables: `CREATE TABLE [IF NOT EXISTS]` with `PRIMARY KEY` (an `INTEGER
  PRIMARY KEY` is the rowid), `NOT NULL`, `UNIQUE`, `CHECK`, `DEFAULT`,
  generated columns (in those, a `CHECK` and an index `date('now')` and other
  readings of the clock are errors, as in SQLite: they would say another thing
  tomorrow); SQL keywords are names only in quotes (`"order"`), and the error
  says so; `INTEGER PRIMARY KEY AUTOINCREMENT` (rowids never
  used again, also after a `DELETE` or an `INSERT OR FAIL` that stopped in the
  middle, whose numbers SQLite forgets; `sqlite_sequence` lists the largest, and
  `DELETE FROM sqlite_sequence WHERE name = 't'` lets an emptied table start
  from 1 again, `UPDATE … SET seq` from another number);
  `CREATE TEMP TABLE` (see "TEMP tables, views and triggers");
  names may carry SQLite's schemas, `main.t` (the file's tables) and
  `temp.t` (TEMP tables), also `main.t.col`; `temp.t` of a table in the
  file is "no such table: temp.t", as SQLite;
  `STRICT` tables (types `INT`, `INTEGER`, `REAL`,
  `TEXT`, `BLOB`, `ANY`; a value of another type is a `check_violation`
  "cannot store TEXT value in INT column t.a", as SQLite);
  `CREATE TABLE name AS SELECT …` (columns named after
  the results, `a:1` for a repeated name, declared types `INT`, `REAL`,
  `TEXT`, `NUM` or none from each result's affinity, as SQLite; `changes`
  counts the rows); `DROP TABLE`; `ALTER TABLE … ADD COLUMN / RENAME TO /
  RENAME COLUMN / DROP COLUMN` (views and triggers that use the table
  follow a new name; a column that one reads cannot be dropped), `ADD
  [CONSTRAINT name] CHECK (…) / DROP CONSTRAINT name / ALTER [COLUMN] c SET NOT
  NULL / … DROP NOT NULL` (as SQLite since 3.53; the rows that are there must
  keep a new constraint, and the error names one that does not). `CREATE [UNIQUE]
  INDEX`, `DROP INDEX`
  (unique indexes are enforced). See "Indexes and query plans" below.
  Collations `BINARY`, `NOCASE` (ASCII letters fold) and `RTRIM`
  (trailing spaces ignored) on columns, in index and `UNIQUE` key
  columns, and after any expression (see "More SQL (stage 13)").
- Queries: `SELECT [DISTINCT]`, joins (`INNER`, `LEFT`, `CROSS`, comma,
  `NATURAL`, `ON`, `USING`, joins in brackets: `a LEFT JOIN (b JOIN c ON …)
  ON …`; `RIGHT` and `FULL [OUTER]` anywhere in the chain:
  the matched rows, then the right table's unmatched rows with NULLs, a
  `USING` column being `coalesce(left, right)` as in SQLite), subqueries (scalar, `IN`, `EXISTS`,
  correlated, also from inside `ON`, a `FROM` subquery or a `WITH` table), `GROUP BY`/`HAVING`, `ORDER BY … NULLS FIRST|LAST`,
  `LIMIT/OFFSET`, `UNION [ALL]`, `INTERSECT`, `EXCEPT`, `VALUES`, `WITH
  [RECURSIVE]`. As in SQLite, `UNION`, `INTERSECT` and `EXCEPT` return
  their rows sorted by all columns when there is no `ORDER BY` (texts
  compared, deduplicated and ordered with each column's collation: that of
  the leftmost core whose column has one, e.g. a `NOCASE` column), a table
  scan returns rows in rowid order, and `GROUP BY` returns its groups in
  key order (descending for one `GROUP BY` term without an index and one
  `DESC` `ORDER BY` term, which decides the order of ties there); the
  columns of a `WITH` table or `FROM (SELECT …)` compare with the
  affinity of their expression (a column keeps its column's, a `CAST`
  its type's, anything else has none), and so does a scalar subquery.
  `WITH RECURSIVE` runs as SQLite's queue: one row at a time leaves it
  (first in first out, or by the recursive select's `ORDER BY`), its
  `LIMIT` and `OFFSET` count added rows, several initial and recursive
  `SELECT`s may be joined by `UNION [ALL]` (duplicates and the order go by
  the columns' collations; a recursive `SELECT` reads the table once, in its
  `FROM`, without aggregates and windows, or it is an error; the word
  `RECURSIVE` may be left out), and a simple `SELECT … FROM
  cte … LIMIT n` takes rows as it needs them (so an outer `LIMIT` ends a
  recursion that would not end by itself; a materialized recursive table
  stops at 10,000,000 rows or 1 GB with `too_complex`). A name inside an `ORDER BY`
  expression that is no column of the FROM tables names a result alias.
  `ORDER BY 2` and `GROUP BY 2` name the second result column (an
  integer literal within 32 bits; larger integers, reals and
  `TRUE`/`FALSE` are constants; a number past the last column is a
  `syntax_error`).
- Literals and operators in addition: `x IS [NOT] TRUE|FALSE`, digits
  grouped with `_`, and window definitions built on a named one:

```
CREATE TABLE sales (region TEXT, month INTEGER, amount INTEGER);
INSERT INTO sales VALUES ('n', 1, 1_000), ('n', 2, 500), ('s', 1, 700);
SELECT region, month, sum(amount) OVER (w ORDER BY month) AS running, amount > 600 IS TRUE AS big FROM sales WINDOW w AS (PARTITION BY region);
{"ok": true, "columns": ["region", "month", "running", "big"], "rows": [["n", 1, 1000, 1], ["n", 2, 1500, 0], ["s", 1, 700, 1]]}
```
- Row values, as SQLite: `(a, b)` or a subquery with several columns,
  compared with `=`, `<>`, `<`, `<=`, `>`, `>=`, `IS [NOT]`, `BETWEEN`,
  `CASE (a, b) WHEN (x, y)`, tested with `IN (SELECT x, y …)`, `IN (VALUES
  …)` or `IN ((x, y), …)`, and assigned with `UPDATE … SET (a, b) = (…)`
  (also a subquery, and in `DO UPDATE SET`). Anywhere else a row value is
  a `syntax_error` "row value misused". A keyset page:

```
CREATE TABLE c (last TEXT, first TEXT, n INTEGER);
INSERT INTO c VALUES ('Lee', 'Al', 1), ('Lee', 'Bo', 2), ('Ng', 'Cy', 3);
SELECT first FROM c WHERE (last, first) > ('Lee', 'Al') ORDER BY last, first LIMIT 2;
{"ok": true, "columns": ["first"], "rows": [["Bo"], ["Cy"]]}
UPDATE c SET (first, n) = ('Di', n * 10) WHERE last = 'Ng';
{"ok": true, "changes": 1}
```
  With an index that begins with the first column such a page is as quick
  at the end of a list as at its beginning; so is the same written as
  `last > 'Lee' OR (last = 'Lee' AND first > 'Al')`.

- Window functions with `OVER ([PARTITION BY …] [ORDER BY …])`, in the
  result columns and `ORDER BY`, also over `GROUP BY` groups (aggregates
  inside `OVER` and in the arguments): `row_number()`, `rank()`,
  `dense_rank()`, `percent_rank()`, `cume_dist()`, `ntile(n)`, `lag(x [,
  offset [, default]])`, `lead(…)`, `first_value(x)`, `last_value(x)`,
  `nth_value(x, n)`, and the aggregates `count`, `sum`, `total`, `avg`,
  `min`, `max`, `group_concat` (no `DISTINCT`). Frames: `ROWS`, `RANGE`
  or `GROUPS`, `[BETWEEN] UNBOUNDED PRECEDING | n PRECEDING | CURRENT ROW
  | n FOLLOWING | UNBOUNDED FOLLOWING [AND …]`, `EXCLUDE NO OTHERS |
  CURRENT ROW | GROUP | TIES`; without one, SQLite's default (from the
  partition's first row to the current row's last peer, or the whole
  partition without `ORDER BY`). `RANGE` with an offset needs exactly one
  `ORDER BY` term. Named windows: `WINDOW w AS (…)` after `HAVING`, then
  `OVER w`; `FILTER (WHERE …)` on aggregate window functions. Not yet:
  `OVER (w ORDER BY …)`.

  ```
  SELECT d, sum(amt) OVER (ORDER BY d) AS running,
         avg(amt) OVER (ORDER BY d ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING) AS smooth FROM s;
  {"ok": true, "columns": ["d", "running", "smooth"], "rows": [[1, 10, 15.0], [2, 30, 11.666666666666666], [3, 35, 21.666666666666668], [4, 75, 22.5]]}
  ```
  (`s` holds `(1, 10), (2, 20), (3, 5), (4, 40)`.)
- Self-description: `SELECT * FROM minidb_schema;` lists tables and named
  indexes (vector indexes too) with `type`, `name`, `table_name` and
  `sql` (as the statement was written, with what `ALTER TABLE` changed, as in
  SQLite; for tables made before 2026-12-24 a text made from the catalog;
  tables and indexes together in creation order, as SQLite's
  `sqlite_schema`: an index created after a later table comes after that
  table; a table dropped and created again moves to the end).
  `sqlite_schema` and `sqlite_master` are the same list as SQLite's tools
  ask for it (`type`, `name`, `tbl_name`, `rootpage`, `sql`; with the
  automatic indexes of keys, without a text, and `sqlite_sequence`):
  ```
  SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%';
  ```
  ```
  CREATE TABLE stock (id INTEGER PRIMARY KEY, n INT, CONSTRAINT some CHECK (n >= 0));
  INSERT INTO stock VALUES (1, 5), (2, NULL);
  ALTER TABLE stock ADD CONSTRAINT few CHECK (n < 50);
  ALTER TABLE stock ALTER COLUMN n SET NOT NULL;
  {"ok": false, "error": {"code": "not_null_violation", "message": "NOT NULL constraint failed: stock.n", "line": 4, "column": 13, "hint": "a row that is there breaks it: column stock.n of table stock cannot be NULL (value: null)"}}
  ALTER TABLE stock DROP CONSTRAINT some;
  ALTER TABLE stock RENAME n TO pieces;
  SELECT sql FROM sqlite_schema;
  {"ok": true, "columns": ["sql"], "rows": [["CREATE TABLE stock (id INTEGER PRIMARY KEY, pieces INT, CONSTRAINT few CHECK (pieces < 50))"]]}
  ```
  Also `minidb_methods`
  and `minidb_models` (below). The columns of a table or view, as SQLite
  gives them: `PRAGMA table_info(t)` or `SELECT … FROM
  pragma_table_info('t')` (cid, name, declared type, notnull, the DEFAULT
  text, position in the primary key; generated columns left out; a
  view's columns have SQLite's types: the declared one, or the name of
  the expression's affinity, e.g. `BLOB` for a column without a type;
  over a `UNION` and the like, `BLOB` where the parts mix text and
  numbers);
  `PRAGMA table_xinfo(t)` lists them too, with a 7th column `hidden`: 2
  for a VIRTUAL generated column, 3 for a STORED one, as SQLite; minidb
  stores both kinds, and tables written before 2026-12-22 06:30 UTC show
  every generated column as 2:
  ```
  CREATE TABLE emp (id INTEGER PRIMARY KEY, name TEXT NOT NULL, dept TEXT DEFAULT 'none');
  PRAGMA table_info(emp);
  {"ok": true, "columns": ["cid", "name", "type", "notnull", "dflt_value", "pk"], "rows": [[0, "id", "INTEGER", 0, null, 1], [1, "name", "TEXT", 1, null, 0], [2, "dept", "TEXT", 0, "'none'", 0]]}
  ```
  Indexes the same way: `PRAGMA index_list(t)` (newest first; PRIMARY KEY
  and UNIQUE constraints under SQLite's names `sqlite_autoindex_t_n`;
  vector indexes are not listed), `PRAGMA index_info(i)` and
  `index_xinfo(i)` (with `desc` for columns written `DESC`), also as
  `pragma_index_list('t')` etc.:
  ```
  CREATE TABLE emp (id INTEGER PRIMARY KEY, name TEXT UNIQUE, dept TEXT);
  CREATE INDEX emp_dept ON emp (dept, name DESC);
  PRAGMA index_list(emp);
  {"ok": true, "columns": ["seq", "name", "unique", "origin", "partial"], "rows": [[0, "emp_dept", 0, "c", 0], [1, "sqlite_autoindex_emp_1", 1, "u", 0]]}
  SELECT name, cid FROM pragma_index_info('emp_dept');
  {"ok": true, "columns": ["name", "cid"], "rows": [["dept", 2], ["name", 1]]}
  ```
  All tables and views: `PRAGMA table_list`, or `FROM pragma_table_list`:
  ```
  CREATE TABLE emp (id INTEGER PRIMARY KEY, name TEXT);
  CREATE VIEW names AS SELECT name FROM emp;
  PRAGMA table_list;
  {"ok": true, "columns": ["schema", "name", "type", "ncol", "wr", "strict"], "rows": [["main", "emp", "table", 2, 0, 0], ["main", "names", "view", 1, 0, 0], ["main", "sqlite_schema", "table", 5, 0, 0]]}
  ```
  `PRAGMA database_list`, `collation_list`, `compile_options` and `encoding`
  answer too, `PRAGMA function_list` (or `FROM pragma_function_list`) names
  every SQL function with its numbers of arguments, and there are those of
  foreign keys (see "Foreign keys"). `PRAGMA user_version` and `application_id`
  keep a number each in the database (part of the transaction, and of the
  branch):
  ```sql
  PRAGMA user_version = 5;
  PRAGMA user_version;
  {"ok": true, "columns": ["user_version"], "rows": [[5]]}
  ```
  After `PRAGMA query_only = 1` the session cannot change the database.
  `journal_mode`, `synchronous`, `cache_size`, `busy_timeout`, `temp_store`,
  `locking_mode`, `wal_checkpoint` … are answered as SQLite answers them, and
  change nothing here: a commit is always in the file when it is answered.
  Any other PRAGMA is accepted and does nothing.
- Changes: `INSERT [OR ABORT|FAIL|IGNORE|REPLACE|ROLLBACK] … VALUES /
  SELECT / DEFAULT VALUES`, `UPDATE [OR …]`, `DELETE`, also after `WITH`.
  As in SQLite, `OR FAIL` keeps the rows done before the failing one and
  `OR ROLLBACK` also rolls back an open transaction; a `SET` subquery
  that reads the table being updated sees the rows updated before its
  row (rows in the scan's order, or in rowid order when the scan's index
  holds a changed column, `WHERE` has a subquery, the rowid changes or
  `OR REPLACE` is used). `UPDATE … FROM` (SQLite 3.33+) joins the table
  with the `FROM` items: a row the join reaches several times takes the
  values of the last of them, as in SQLite:
  ```
  CREATE TABLE t (id INTEGER PRIMARY KEY, price REAL);
  CREATE TABLE p (id INTEGER PRIMARY KEY, price REAL);
  INSERT INTO t VALUES (1, 1.0), (2, 2.0);
  INSERT INTO p VALUES (2, 2.5);
  UPDATE t SET price = p.price FROM p WHERE p.id = t.id;
  {"ok": true, "changes": 1}
  SELECT * FROM t;
  {"ok": true, "columns": ["id", "price"], "rows": [[1, 1.0], [2, 2.5]]}
  ```
- `PRIMARY KEY`, `UNIQUE` and `NOT NULL` take an `ON CONFLICT` action
  (`ABORT`, `FAIL`, `ROLLBACK`, `IGNORE`, `REPLACE`), which holds for every
  statement without an `OR …` of its own:
  ```sql
  CREATE TABLE seen (url TEXT UNIQUE ON CONFLICT IGNORE, hits INT NOT NULL ON CONFLICT REPLACE DEFAULT 1);
  {"ok": true, "changes": 0}
  INSERT INTO seen VALUES ('/a', 5), ('/a', 9), ('/b', NULL);
  {"ok": true, "changes": 2}
  SELECT * FROM seen;
  {"ok": true, "columns": ["url", "hits"], "rows": [["/a", 5], ["/b", 1]]}
  ```
- `WITHOUT ROWID` tables keep their rows in the order of the `PRIMARY KEY`
  (also `DESC`, `COLLATE`, several columns), which has to be there and whose
  columns are never `NULL`; they have no `rowid`, and `last_insert_rowid()`
  does not change:
  ```sql
  CREATE TABLE word (text TEXT PRIMARY KEY, n INT) WITHOUT ROWID;
  INSERT INTO word VALUES ('pear', 2), ('apple', 5), ('fig', 1);
  SELECT * FROM word;
  {"ok": true, "columns": ["text", "n"], "rows": [["apple", 5], ["fig", 1], ["pear", 2]]}
  ```
- Operators: all of SQLite's, including `IS [NOT] DISTINCT FROM`. `LIMIT`
  and `OFFSET` take an integer (or text or a real that is one); `NULL`,
  `1.5` or `'abc'` fail with "datatype mismatch", as in SQLite.
- Transactions: `BEGIN`, `COMMIT`, `ROLLBACK`. Every statement outside a
  transaction is committed to the file before its line is printed.
- Functions: `typeof abs coalesce ifnull nullif iif if length lower upper
  substr substring trim ltrim rtrim replace instr round hex quote min max
  like glob unistr unistr_quote` (`coalesce`, `ifnull` and `iif` compute only
  the arguments they need; `iif(c1, v1, c2, v2, …, otherwise)`),
  aggregates `count sum total avg min max group_concat string_agg median
  percentile percentile_cont percentile_disc` (with
  `DISTINCT`, and `ORDER BY` inside the call as in SQLite 3.44+:
  `group_concat(x, ', ' ORDER BY y DESC)`, and `FILTER (WHERE …)`, also
  on aggregate window functions and `json_group_array`/`object`, whose
  `DISTINCT` keeps one NULL as SQLite's;
  argument counts are checked before the statement runs), vector and
  model functions below:
  ```
  CREATE TABLE s (d TEXT, amt INTEGER);
  INSERT INTO s VALUES ('a', 5), ('a', -2), ('b', 7);
  SELECT d, count(*) FILTER (WHERE amt > 0), sum(amt) FILTER (WHERE amt < 0) FROM s GROUP BY d;
  {"ok": true, "columns": ["d", "count(*) FILTER (WHERE amt > 0)", "sum(amt) FILTER (WHERE amt < 0)"], "rows": [["a", 1, -2], ["b", 1, null]]}
  ```

- `generate_series(start, stop [, step])` in `FROM` gives the numbers from
  start to stop in a column `value`, also with arguments from the tables before
  it (as SQLite's shell has it; 20 million rows at most).

```
SELECT dept, count(*) AS n, avg(salary) AS avg_salary FROM emp GROUP BY dept HAVING n > 1;
{"ok": true, "columns": ["dept", "n", "avg_salary"], "rows": [["eng", 2, 110.0]]}
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 3) SELECT group_concat(i, '-') FROM n;
{"ok": true, "columns": ["group_concat(i, '-')"], "rows": [["1-2-3"]]}
UPDATE emp SET salary = -1 WHERE name = 'Bo';
{"ok": false, "error": {"code": "check_violation", "message": "CHECK constraint failed: salary > 0", "line": 6, "column": 1, "hint": "table emp, constraint CHECK (salary > 0)"}}
```

Window functions and `minidb_schema` (another `emp` table, without the
CHECK):

```
SELECT name, dept, rank() OVER (PARTITION BY dept ORDER BY salary DESC) AS r FROM emp ORDER BY dept, r, name;
{"ok": true, "columns": ["name", "dept", "r"], "rows": [["Ann", "eng", 1], ["Bo", "eng", 2], ["Di", "eng", 2], ["Cy", "ops", 1]]}
SELECT dept, count(*) AS n, dense_rank() OVER (ORDER BY count(*) DESC) AS place FROM emp GROUP BY dept ORDER BY place;
{"ok": true, "columns": ["dept", "n", "place"], "rows": [["eng", 3, 1], ["ops", 1, 2]]}
SELECT name, salary, lag(salary) OVER (ORDER BY salary) AS prev, ntile(2) OVER (ORDER BY salary) AS half, cume_dist() OVER (ORDER BY salary) AS cd FROM emp ORDER BY salary, name;
{"ok": true, "columns": ["name", "salary", "prev", "half", "cd"], "rows": [["Cy", 90, null, 1, 0.25], ["Bo", 100, 90, 1, 0.75], ["Di", 100, 100, 2, 0.75], ["Ann", 120, 100, 2, 1.0]]}
SELECT name, first_value(name) OVER (PARTITION BY dept ORDER BY salary DESC) AS top FROM emp ORDER BY name;
{"ok": true, "columns": ["name", "top"], "rows": [["Ann", "Ann"], ["Bo", "Ann"], ["Cy", "Cy"], ["Di", "Ann"]]}
SELECT name, rank() OVER w AS r, lead(name) OVER w AS next FROM emp WINDOW w AS (PARTITION BY dept ORDER BY salary DESC, name) ORDER BY dept, r;
{"ok": true, "columns": ["name", "r", "next"], "rows": [["Ann", 1, "Bo"], ["Bo", 2, "Di"], ["Di", 3, null], ["Cy", 1, null]]}
SELECT dept, group_concat(name, ', ' ORDER BY salary DESC, name) AS staff FROM emp GROUP BY dept;
{"ok": true, "columns": ["dept", "staff"], "rows": [["eng", "Ann, Bo, Di"], ["ops", "Cy"]]}
CREATE INDEX emp_dept ON emp (dept);
SELECT type, name, table_name, sql FROM minidb_schema;
{"ok": true, "columns": ["type", "name", "table_name", "sql"], "rows": [["table", "emp", "emp", "CREATE TABLE emp (id INTEGER PRIMARY KEY, name TEXT NOT NULL, dept TEXT, salary INTEGER)"], ["index", "emp_dept", "emp", "CREATE INDEX emp_dept ON emp (dept)"]]}
```


### Indexes and query plans

Indexes never change results; they only decide which rows a query looks
at. The rest of `WHERE` (and `ON`) is still checked on every row found.

Indexes on expressions and partial indexes (`CREATE [UNIQUE] INDEX i ON
t (lower(email)) WHERE deleted = 0`) are accepted as SQLite's (no
subqueries, aggregates or non-deterministic functions; kept as written in
`minidb_schema`, rewritten by `ALTER TABLE … RENAME`). They find rows for
conditions that name the same expression (`WHERE lower(email) = ?`), a
partial one when `WHERE` also holds its condition (`… AND deleted = 0`, as a
term of the `AND` chain; `x IS NOT NULL` follows from every condition that
holds for no NULL: `x = 5`, `x <> 5`, `x + 1 > y`, `x IS TRUE`). A `UNIQUE`
one is enforced for the rows its `WHERE` keeps, also
with `OR IGNORE`, `OR REPLACE` and `ON CONFLICT DO NOTHING` (the rows'
keys are kept through appends and `UPDATE`s; after a `DELETE` the next
write makes them again):

```
CREATE TABLE u (id INTEGER PRIMARY KEY, email TEXT, deleted INTEGER DEFAULT 0);
CREATE UNIQUE INDEX u_live ON u (lower(email)) WHERE deleted = 0;
INSERT INTO u (email) VALUES ('Ann@x.org');
{"ok": true, "changes": 1}
INSERT INTO u (email) VALUES ('ann@X.org');
{"ok": false, "error": {"code": "unique_violation", "message": "UNIQUE constraint failed: index 'u_live'", "line": 4, "column": 1, "hint": "table u already has a row with the same values of the index u_live: CREATE UNIQUE INDEX u_live ON u (lower(email)) WHERE deleted = 0"}}
UPDATE u SET deleted = 1;
{"ok": true, "changes": 1}
INSERT INTO u (email) VALUES ('ann@X.org');
{"ok": true, "changes": 1}
```

- `WHERE rowid = 5` (or `id = 5` on an `INTEGER PRIMARY KEY`): binary
  search by rowid. Ranges on it (`BETWEEN`, `<`, `<=`, `>`, `>=`) too.
- `WHERE` on the first columns of an index or of a `PRIMARY KEY`/`UNIQUE`
  key: equalities (`=`, `IS NULL`) on any number of them, one of them an
  `IN` list, then a range on the next: `tenant = 5 AND kind IN ('a', 'b')
  AND at > 100` over an index on `(tenant, kind, at)`. Of several indexes
  the one is taken that promises the fewest rows, or fits `ORDER BY`. An
  index is the table's rows sorted by its columns, then rowid, so the rows
  found come in that order, as in SQLite. It is built in memory when
  queries want it (tables of more than 4096 rows: the second one) and then
  follows every change. The constant is converted as
  SQLite's comparison rules convert it (`name = 5` on a `TEXT` column
  looks for `'5'`); when the comparison would convert the column's values
  instead, the table is scanned.
- `a = 1 OR b = 2` when every side has an index (or names the rowid): the
  rows of each side, each row once; also `(a, b) IN ((1, 2), (3, 4))`.
- `col LIKE 'abc%'` through an index on `col` with `NOCASE`, `col GLOB
  'abc*'` through an ordinary one: the texts that start so.
- The same for an index on an expression, with a collation (`email TEXT
  COLLATE NOCASE UNIQUE`: `WHERE email = 'ann@X.org'`) and a partial one:
  their values are computed once and kept in memory next to the table.
  With `CREATE INDEX i ON t(lower(name))` also `ORDER BY lower(name) LIMIT
  10`, `min(lower(name))`, `max(…)` and the first groups of `GROUP BY
  lower(name) LIMIT 10` read only the rows they need, from the file, too.
- Joins: each table after the first finds its rows through an equality
  term of its `ON` (or of `WHERE`, unless it is a `LEFT JOIN`) whose other
  side is a constant or a column of an earlier table, using the rowid or
  an index (by as many of its columns as there are such terms, and a range
  on the next: `ON b.tenant = a.tenant AND b.at > a.at`); the outermost table uses `WHERE` terms with constants
  (rowid ranges too). Inner joins of up to four tables (comma joins too,
  and a two-table `LEFT JOIN` whose right table `WHERE` compares, which
  makes it an inner join) loop in the order SQLite's planner picks
  without statistics (tables that can be looked up by rowid or index go
  inside; local `WHERE` terms, ranges most, keep a table outside), so
  rows come in SQLite's order without `ORDER BY`. `CROSS JOIN` and
  `LEFT JOIN` keep the written order.
- Joins by a range (`JOIN e ON e.at >= s.start AND e.at < s.end`, `o.id
  BETWEEN c.id AND c.id + 3`) read only that range, by rowid or through an
  index; with both bounds one is made for the statement if there is none.
- Joins by an `OR` of such conditions, or by a list (`JOIN msg m ON
  m.sender = u.id OR m.receiver = u.id`, `u.id IN (m.sender, m.receiver)`),
  look up each side; so do correlated subqueries on one table. A side
  without an index gets a hash table.
- Every other condition of a join is tested as soon as its tables have a
  row, also `LIKE`, `IN`, `OR`, functions and subqueries.
- `… UNION ALL … ORDER BY day DESC LIMIT 20` reads the first rows of each
  part only (through its index if it has one); `UNION`, too. A query on
  such a subquery, view or `WITH` table goes into its parts, if their
  columns have the same types: `SELECT count(*) FROM all_events`, `… WHERE
  user = 7 LIMIT 10`, joins, and `ORDER BY vec_distance_cosine(emb, …)
  LIMIT 10` over the vectors of several tables, whose indexes are used.
- `ORDER BY a, b … LIMIT k` on one table stops after `k` (+ `OFFSET`)
  rows when the rows already come in that order (index columns then
  rowid, or rowid order), and `ORDER BY col LIMIT k` reads an index on
  `col` in order. `ORDER BY … DESC` (all terms DESC) reads the index or
  the rowid order backwards, with or without `LIMIT`, so equal keys come
  last rowid first, as from SQLite; terms on a column that `WHERE col =
  constant` fixes are left out first (they order nothing).
- Rows whose order the query leaves open (no `ORDER BY`, equal keys in it,
  `DISTINCT` values, `group_concat`) come in the order of the index that
  SQLite would read the table by: one that finds the rows `WHERE` asks
  for, gives `ORDER BY`'s order (also backwards) or holds every column the
  query reads (EXPLAIN: `SCAN t USING COVERING INDEX i`), also an index with
  `DESC`, on expressions or a partial one; so do the rows that `UPDATE OR IGNORE` changes, one after the
  other, and those of each table of a join; for tables of up to 4096 rows.
  Window functions read their rows in the same way. Groups without
  `ORDER BY` come sorted by the `GROUP BY` terms, or in the order of an
  index that holds each group's rows together (`GROUP BY b, a` with an
  index on `(a, b DESC)`: by `a`, then `b` downwards).
- Joins of up to 8 tables run in the order SQLite's planner picks without
  statistics, also around LEFT JOINs (one whose rows of NULLs `WHERE` or a
  later `ON` drops is an inner join), and a table SQLite would read
  through an automatic index (no index of its own on the joined column)
  gives its rows in that index's order (tables up to 4096 rows): the
  joined columns, then the others the query reads. `RIGHT` and `FULL JOIN`s
  run as written, the rows without a partner last, by the index that SQLite
  finds them with. So rows without
  `ORDER BY`, ties and `group_concat` come as from SQLite, as far as SQL
  leaves them open. A query of counts, sums, `min` and `max`, whole or by
  groups, cannot show that order: from 4096 rows on it starts from the
  table that leaves the least to do by the tables' real sizes (`SELECT
  count(*) FROM orders o JOIN customers c ON c.id = o.cust WHERE c.name
  LIKE '%ann%'` from the customers that pass). `CROSS JOIN` fixes the order.
- `col IN (constant, …)` on the rowid or an indexed column reads only
  the rows of the listed keys (sorted, each key once, converted by the
  column's affinity as `=` would); `NULL` in the list matches nothing.
- A condition that reads no row (`(SELECT flag FROM settings) = 1`) is
  tested once: if it is not true, no table is read.
- `UPDATE` and `DELETE` find their rows the same way as a one-table
  `SELECT` (rowid, column index, `IN` lists, ranges).
- A view, a `WITH` table or a `FROM (SELECT …)` that only picks, computes
  or joins columns and filters rows is read as part of the query, as in
  SQLite: `SELECT * FROM v WHERE id = 5` looks up one row, and `ORDER BY`
  a distance computed in a subquery `LIMIT 10` searches like the query
  written in one piece. With `DISTINCT`, `GROUP BY`, aggregates, `LIMIT`,
  window functions or a compound in it (or `AS MATERIALIZED`) its rows
  are stored first, but only those the query can use: conditions on
  `GROUP BY` or `PARTITION BY` columns move into it (`SELECT * FROM totals
  WHERE customer = 5` reads that customer's rows, also when the 5 comes
  from `t.customer = c.id AND c.id = 5`), and so does the `LIMIT` of a query
  that does nothing else. A `WITH` table read at several places is computed
  once for all of them, but a place that asks for `customer = 5` or `customer
  IN (5, 7)` gets those rows alone. `UNION ALL` views and subqueries pass
  conditions, totals, `ORDER BY` and `LIMIT` on to their parts.
- Parameters and totals may stand in `FROM`: in `WITH p AS (SELECT avg(amount)
  AS a FROM orders) SELECT … FROM orders, p WHERE amount > p.a` the one row of
  `p` is worked out first, and the query runs as with numbers in its place.
  So does the row that a search starts from: `FROM chunks a, chunks b WHERE
  a.id = 7 ORDER BY vec_distance_cosine(a.v, b.v) LIMIT 10`.
- Window functions that look at no later row (`row_number`, `rank`,
  `dense_rank`, `lag`, running totals over a unique order) and share one
  window read only the rows needed: `row_number() OVER (ORDER BY amount
  DESC) … LIMIT 10`, or `… WHERE rn <= 10` around it, finds the first ten as
  `ORDER BY … LIMIT 10` does, through an index, a vector index (`OVER
  (ORDER BY vec_distance_cosine(…))`) or the posting lists; with
  `PARTITION BY`, `WHERE rn <= n` keeps the first n rows of each partition
  in one pass; if the query around it wants only the first of those by the
  same value (the best chunk of each of the ten nearest documents: `… OVER
  (PARTITION BY doc ORDER BY d) AS rn …) WHERE rn = 1 ORDER BY d LIMIT 10`),
  it reads the first rows of all, more of them if they are not enough. The
  nearest rows for each row of another table (`SELECT … FROM
  (SELECT a.id, b.title, row_number() OVER (PARTITION BY a.id ORDER BY
  vec_distance_cosine(a.emb, b.emb)) AS rn FROM chunks a JOIN chunks b ON b.id
  <> a.id) WHERE rn <= 3`) are found by a search per row, not from the
  distances of all pairs: `PARTITION BY` has the id of the one table, and
  what ties it to the other is `<>` or an equality with an indexed column (`b.topic
  = a.topic`: the nearest of the same topic). So is the nearest one by a group:
  `SELECT a.id, b.id, min(vec_distance_cosine(a.emb, b.emb)) FROM chunks a
  JOIN chunks b ON b.id <> a.id GROUP BY a.id`.
- `WHERE (a.x = b.y AND …) OR (a.x = b.y AND …)`, a join written in every side
  of an `OR`, joins by `a.x = b.y`; so does an `ON`. (An equality with a
  constant that all sides have finds rows by an index.)
- A correlated subquery runs once for each different set of values of the
  outer columns it reads (up to 4 columns, 262,144 sets), not once per
  row: `(SELECT name FROM c WHERE c.id = o.cust)` over a million orders
  of 10,000 customers makes 10,000 lookups. In a query on one table such a
  subquery (one row at most, by a column whose values are all different) is a column
  as good as the table's own where it is grouped, filtered or sorted by, or
  summed: its values are kept until one of the two tables changes.
- `EXISTS (SELECT 1 FROM acl a WHERE a.doc = c.doc AND a.user = 42)` in the
  `WHERE` of a large table is run as `c.doc IN (SELECT a.doc FROM acl a WHERE
  a.user = 42)` where that finds few values and no other condition leaves few
  rows: a search with permissions looks only at the rows allowed.
- Where that has cost as much as reading the inner table once, the rest of
  the rows are answered from that: `EXISTS (SELECT 1 FROM t b WHERE b.k = a.k
  AND b.x > a.x)` (also `<>`, `BETWEEN`, up to 8 equalities), an aggregate
  (`count`, `sum`, `total`, `avg`, `min`, `max`) of the rows of a key, or of
  those up to an `x` or between two, and the row before or after one
  (`… AND b.x < a.x ORDER BY b.x DESC LIMIT 1`). So running sums, gaps to the
  previous row and "has a later one" take one sort instead of a query per row,
  with or without an index.
- `a LEFT JOIN b ON … WHERE b.id IS NULL` (the rows without a partner) stops
  at the first partner of each row.
- Joins on such a stored result (16 rows or more)
  get an automatic index on the joined column, as in SQLite, unless the
  comparison would convert some of its values. So do stored tables of 256
  rows or more whose joined column has no index (kept in memory until the
  table changes; never written to the file or listed). The other side of
  the `=` may be any expression of the earlier tables (`b.k = a.k + 1`).
- A correlated subquery's `WHERE col = <outer expression>` reads `col`'s
  index (or an automatic one on a stored table of 256+ rows) each time it
  runs, instead of scanning the table once per outer row.
- `t MATCH 'constant'` on an fts5 table reads only the rows the posting
  index finds (see "Keyword search"); with `ORDER BY rank LIMIT k` (or
  `bm25(t, …)` with constant weights) the candidates are scored in one pass and
  only those that can be among the first `k` go on through the query.
- `ORDER BY vec_distance_cosine(col, constant) LIMIT k` (also
  `vec_distance_l2`, either argument order, `DESC`, with any `WHERE`):
  the distances of all rows `WHERE` keeps are computed in one loop on all
  processor cores, and only the rows that can be among the first `k`
  (ties included) are sorted. The answer is the one a full sort gives.
  `WHERE vec_distance_cosine(col, constant) < number` on the same distance
  costs that search nothing (the nearest `k` are found, then those over
  the number dropped); without the `ORDER BY … LIMIT` the rows under the
  number are found through the column's index or clusters where few enough
  reach that near, else in one loop (tables of 1024 rows or more). A number on a
  score (`round(1 - vec_distance_cosine(…), 2) >= 0.8`) counts, too. Without
  an index, conditions that take longer to test than a distance to compute
  (functions, for example) are tested on the nearest rows first, if about an
  eighth of the rows or more pass them.
- Joins by a distance under a number, such as the near-duplicates of a
  table in itself (`FROM chunks a JOIN chunks b ON b.id > a.id AND
  vec_distance_cosine(a.emb, b.emb) < 0.05`, also `LEFT JOIN`, `EXISTS`
  and scores like `1 - vec_distance_cosine(…) > 0.95`), search the near
  rows for each outer row in the same way. A table without an index gets
  clusters for it once enough rows have asked. EXPLAIN QUERY PLAN shows
  `SEARCH b BY vec_distance_cosine ON emb (rows within 0.05)`.
- The nearest pairs of all (`SELECT a.id, b.id FROM chunks a JOIN chunks b ON
  a.id < b.id ORDER BY vec_distance_cosine(a.emb, b.emb) LIMIT 10`, also a
  score `DESC`) are searched that way, too: the best pairs so far say how
  near the others have to be. The columns must have a distance in every row
  (no NULL, no zero vector), or the term `NULLS LAST`.
- The query vector (`constant` here) may also come from elsewhere in the
  statement, as long as it is one for the whole query: a scalar subquery
  (`ORDER BY vec_distance_cosine(emb, (SELECT emb FROM chunks WHERE id =
  7))`), a table of one row (`WITH q AS (SELECT embed('…') AS v) … FROM
  chunks, q ORDER BY vec_distance_cosine(emb, q.v)`), a row found by its id
  (`FROM chunks a, chunks b WHERE a.id = 7 …`), or the enclosing query (`SELECT
  a.id, (SELECT b.id FROM chunks b WHERE b.id <> a.id ORDER BY
  vec_distance_cosine(b.emb, a.emb) LIMIT 1) FROM chunks a`: a search per row).
  `SELECT min(vec_distance_cosine(emb, constant))` is such a search, too.
- Scores made of a distance or a rank count as that distance: `SELECT id,
  1 - vec_distance_cosine(emb, constant) AS score … WHERE score > 0.5
  ORDER BY score DESC LIMIT 10`, also `100 * (1 - d / 2)`, `1 / (1 + d)`,
  `round(d, 3)`, `-rank`: one distance (or rank) with `+ - * /` and
  constants or `round()` around it. So do `max(1 - d)` and `1 - min(d)`
  with `GROUP BY`.
- Other terms may be in such a score: `ORDER BY vec_distance_cosine(emb,
  constant) - created * 1e-10`, `… * CASE lang WHEN 'en' THEN 0.9 ELSE 1 END`,
  `0.8 * (1 - d) + 0.2 * boost DESC`, also with columns of joined tables. From
  the least and the largest value of those columns and the scores of the
  nearest rows follows how far away a row of the first ten can be at most, and
  only the rows within that distance get a score (200,000 vectors of 256
  numbers: 4 instead of 15 ms, 6 to 16 instead of 68 to 130 in a fresh process). For
  `+ - * /`, `CASE`, `iif()`, `coalesce()`, `min()`, `max()`, `round()` and
  functions of one table's columns; where a missing score would come first,
  only if none is missing. Not in what `EXPLAIN QUERY PLAN` shows. The rank of
  a keyword search may be one of the terms, `… FROM chunks_fts f JOIN chunks c ON
  c.id = f.rowid WHERE f MATCH 'word' ORDER BY 0.7 * (1 - d) - 0.3 * bm25(f) DESC
  LIMIT 10` (a word in 170,000 of 200,000 texts, vectors of 384 numbers: 1.5
  instead of 23 ms, 60 instead of 330 in a fresh process). Where the other terms
  tell more than the distance, each row's score gets bounds from the vectors'
  8-bit copies first.
- The same over joins: `SELECT d.title FROM chunks c JOIN docs d ON d.id =
  c.doc_id ORDER BY vec_distance_cosine(c.emb, constant) LIMIT 10`, also
  with conditions on `docs`, finds the nearest chunks first (through a
  vector index if there is one) and joins only those, more of them if too
  few pass, or, where the other tables' conditions leave few rows, finds
  those and compares their distances (`JOIN acl a ON a.doc = c.doc_id WHERE
  a.user = 42`); so do `ORDER BY rank` (or `bm25(f)`) `LIMIT k` of an fts5 table
  joined to others, and `GROUP BY c.doc_id ORDER BY min(vec_distance_…)
  LIMIT k` (the nearest chunk of each document).
- A join whose `WHERE` requires `a.x IS NOT NULL OR b.y IS NOT NULL`, with
  `a` and `b` joined to the first table by `a.k = t.col` / `b.k = t.col`
  (numeric keys), skips the first table's rows whose key is in neither
  `a` nor `b` (the hybrid search query of stage 8 does this).
- `x IN (SELECT …)` with an uncorrelated subquery, and `x IN (…)` with 8
  or more constants, test each row against a hash set of the values
  (built once per statement, converted as the comparison converts them),
  instead of comparing with every value.
- A join by the values of a subquery looks each of them up: the three
  nearest chunks of every query are `FROM queries q JOIN chunks c ON c.id IN
  (SELECT b.id FROM chunks b ORDER BY vec_distance_cosine(b.emb, q.emb) LIMIT
  3)`: one search per query.
- Not yet: mixed ASC/DESC index order.

`EXPLAIN QUERY PLAN SELECT …` shows which of these paths a query took. The
query runs (its rows are thrown away) and each decision is listed once, in
SQLite's columns `id, parent, notused, detail`; subqueries add their lines
to the same flat list. Statements other than `SELECT` are not run, and
plain `EXPLAIN` answers the same way.

```
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, v VECTOR(3));
-- (500 rows inserted)
CREATE INDEX ta ON t(a);
EXPLAIN QUERY PLAN SELECT * FROM t WHERE a = 5;
{"ok": true, "columns": ["id", "parent", "notused", "detail"], "rows": [[2, 0, 0, "SEARCH t USING INDEX ta (a=?)"]]}
EXPLAIN QUERY PLAN SELECT id FROM t ORDER BY vec_distance_cosine(v, vector('[1,2,3]')) LIMIT 5;
{"ok": true, "columns": ["id", "parent", "notused", "detail"], "rows": [[2, 0, 0, "VECTOR TOP 5 BY vec_distance_cosine ON t.v: exact distances (distance method avx2_f32b), no vector index"], [3, 0, 0, "USE TEMP B-TREE FOR ORDER BY"]]}
```

Lines you may see: `SCAN t`, `SCAN t USING INDEX i (in ORDER BY order)`,
`VECTOR TOP k BY … USING VECTOR INDEX i (ivf, exact: lists scanned of
all, rows tested)`, `VECTOR TOP k: int8 bounds kept m of n rows for
exact distances`,
`SEARCH t USING INTEGER PRIMARY KEY (rowid=?)` (or `rowid>?`, `rowid<?`),
`SEARCH t USING INDEX i (col=?)` (`AUTOMATIC INDEX` for automatic ones,
`AUTOMATIC HASH INDEX` for a join's hash table, `MULTI-INDEX OR (…)` for
the sides of an `OR`,
`sqlite_autoindex_t_N` for `PRIMARY KEY`/`UNIQUE` keys, `FOR IN-LIST`
for `IN` lists and for `IN (SELECT …)` of a subquery that does not read
the outer row, whose own lines follow), `LEFT-JOIN SEARCH …`, `SEARCH t USING FTS5 POSTINGS
(MATCH)`, `TOP k BY rank FROM THE POSTINGS`, `VECTOR TOP k BY …`,
`SEMI-JOIN FILTER ON t`, `FILTER t BY THE KEYS OF u` (the rows of `u` are
read first, then those of `t` that have a partner among them), `USE TEMP B-TREE FOR ORDER BY` / `DISTINCT` and
`USE HASH TABLE FOR GROUP BY`. Queries without a table list nothing.

### More SQL (stage 13)

Date and time functions (`date`, `time`, `datetime`, `julianday`,
`unixepoch`, `strftime` with every SQLite format, `timediff`, the
modifiers incl. `floor`/`ceiling`, `end of month` (year, day), `weekday -5`
(the Friday before), `auto`, `subsec`, `localtime`/`utc`,
and `CURRENT_DATE`/`CURRENT_TIME`/`CURRENT_TIMESTAMP`; `'now'` is read
once per statement), `printf`/`format` (SQLite's own formatting: flags
`- + 0 # ! ,`, `*` widths, `%q %Q %w %c %z`, floats with 16 significant
digits), math functions (`sqrt pow exp ln log log10 log2 floor ceil trunc
mod pi`, trigonometric and hyperbolic, `degrees radians`), `char`,
`unicode`, `concat`, `concat_ws`, `sign`, `octet_length`, `unhex`,
`zeroblob`, `random`, `randomblob`, and about the connection
`last_insert_rowid()`, `changes()` (rows of the last `INSERT`, `UPDATE`
or `DELETE`; 0 after a failed one, but `OR FAIL` counts the rows it kept), `total_changes()`, `sqlite_version()`
(the SQLite minidb follows). `WITH x AS [NOT] MATERIALIZED (…)`, `FROM t
INDEXED BY i` (the index must exist) and `NOT INDEXED` are hints: they decide
the order rows come in without `ORDER BY`, as in SQLite; so do `unlikely(x)`, `likely(x)` and
`likelihood(x, 0.1)`, which give `x`; `ANALYZE`, `VACUUM` and `REINDEX` do nothing (`VACUUM INTO` is
refused):

```
SELECT date('2024-02-29', '+1 year'), datetime(1700000000, 'unixepoch'), strftime('%Y-%W', '2024-06-15'), julianday('2000-01-01');
{"ok": true, "columns": ["date('2024-02-29', '+1 year')", "datetime(1700000000, 'unixepoch')", "strftime('%Y-%W', '2024-06-15')", "julianday('2000-01-01')"], "rows": [["2025-03-01", "2023-11-14 22:13:20", "2024-24", 2451544.5]]}
SELECT printf('%5.2f|%-6s|%05d|%x', 3.14159, 'ab', 42, 255), sqrt(2), pow(2, 10), char(72, 105), unicode('é');
{"ok": true, "columns": ["printf('%5.2f|%-6s|%05d|%x', 3.14159, 'ab', 42, 255)", "sqrt(2)", "pow(2, 10)", "char(72, 105)", "unicode('é')"], "rows": [[" 3.14|ab    |00042|ff", 1.4142135623730952, 1024.0, "Hi", 233]]}
CREATE TABLE t(id INTEGER PRIMARY KEY, a);
INSERT INTO t(a) VALUES ('x'), ('y');
SELECT last_insert_rowid(), changes(), total_changes();
{"ok": true, "columns": ["last_insert_rowid()", "changes()", "total_changes()"], "rows": [[2, 2, 2]]}
```

JSON (text, JSON5 input accepted; also SQLite's binary JSON: every function
takes such a blob, and the `jsonb_…` name of one that gives JSON gives a blob:
`jsonb`, `jsonb_array`, `jsonb_set`, `jsonb_group_array`, `jsonb_each` …): `json`, `json_valid`, `json_type`,
`json_extract`, `->` (JSON) and `->>` (SQL value; both with a path, a key, a
number or `'[2]'`), `json_array`,
`json_object`, `json_array_length`, `json_set`/`json_insert`/
`json_replace`/`json_remove`, `json_array_insert`, `json_quote`, `json_patch` (RFC 7396 merge),
`json_pretty` (indent 4 spaces or the second argument),
`json_error_position` (0 = valid, else the character where it goes wrong),
`json_group_array`,
`json_group_object`, and the table functions `json_each`/`json_tree`
(also next to a table: `FROM t, json_each(t.doc, '$.tags')`; as a filter,
`'red' IN (SELECT value FROM json_each(t.doc, '$.tags'))` is quickest). Values made
by a JSON function stay JSON inside another one, as in SQLite:

```
SELECT json_extract('{"a": [1, {"b": "x"}]}', '$.a[1].b'), '{"a": 5}' ->> 'a', json_set('{"a": 1}', '$.b', json_array(1, 2));
{"ok": true, "columns": ["json_extract('{\"a\": [1, {\"b\": \"x\"}]}', '$.a[1].b')", "'{\"a\": 5}' ->> 'a'", "json_set('{\"a\": 1}', '$.b', json_array(1, 2))"], "rows": [["x", 5, "{\"a\":1,\"b\":[1,2]}"]]}
SELECT json_patch('{"a": 1, "b": {"c": 2}}', '{"b": {"c": null, "d": 3}}'), json_pretty('[1, {"x": 2}]', ' ');
{"ok": true, "columns": ["json_patch('{\"a\": 1, \"b\": {\"c\": 2}}', '{\"b\": {\"c\": null, \"d\": 3}}')", "json_pretty('[1, {\"x\": 2}]', ' ')"], "rows": [["{\"a\":1,\"b\":{\"d\":3}}", "[\n 1,\n {\n  \"x\": 2\n }\n]"]]}
SELECT key, value, type FROM json_each('{"x": 1, "y": [2, 3]}');
{"ok": true, "columns": ["key", "value", "type"], "rows": [["x", 1, "integer"], ["y", "[2,3]", "array"]]}
```

`RETURNING` on `INSERT`/`UPDATE`/`DELETE` (the statement then answers
rows; if an expression in it fails, the statement changes nothing), upserts (`ON CONFLICT [(cols)] DO NOTHING | DO UPDATE SET … [WHERE
…]` with `excluded.col`, several clauses, `INSERT INTO t AS x … DO UPDATE SET
n = x.n + 1`; also `INSERT OR REPLACE/IGNORE`, `REPLACE INTO`), a second name
for the table in `UPDATE t AS x` and `DELETE FROM t AS x` (and `INDEXED BY i`,
which only has to exist), views (`CREATE [TEMP] VIEW [IF NOT EXISTS] v [(cols)] AS
…`, `DROP VIEW`; listed in `minidb_schema` with type `view`) and
savepoints (`SAVEPOINT s`, `RELEASE s`, `ROLLBACK TO s`, inside or
outside `BEGIN`):

```
CREATE TABLE stock (sku TEXT PRIMARY KEY, qty INTEGER);
INSERT INTO stock VALUES ('a', 1), ('b', 2) RETURNING sku, qty * 10 AS tenfold;
{"ok": true, "columns": ["sku", "tenfold"], "rows": [["a", 10], ["b", 20]]}
INSERT INTO stock VALUES ('a', 5) ON CONFLICT (sku) DO UPDATE SET qty = qty + excluded.qty RETURNING *;
{"ok": true, "columns": ["sku", "qty"], "rows": [["a", 6]]}
CREATE VIEW low AS SELECT sku FROM stock WHERE qty < 5;
SELECT * FROM low;
{"ok": true, "columns": ["sku"], "rows": [["b"]]}
BEGIN;
UPDATE stock SET qty = 0;
SAVEPOINT s1;
DELETE FROM stock;
ROLLBACK TO s1;
COMMIT;
SELECT * FROM stock;
{"ok": true, "columns": ["sku", "qty"], "rows": [["a", 0], ["b", 0]]}
```

Collations follow SQLite's rules: a column's `COLLATE` applies when it is
compared (the left column operand first), sorted, grouped, made
`DISTINCT`, or used in `min`/`max`; an explicit `x COLLATE name` wins
over the columns; `ORDER BY 1 COLLATE NOCASE` sorts result column 1 so.
A key or index column may name its own collation, which decides
uniqueness and upsert conflicts. Comparisons under `NOCASE`/`RTRIM`
scan instead of using an index.

```
CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT COLLATE NOCASE, email TEXT);
CREATE UNIQUE INDEX users_email ON users (email COLLATE NOCASE);
INSERT INTO users (name, email) VALUES ('alice', 'A@x.org'), ('Bob', 'b@x.org'), ('ALICE', 'c@x.org');
{"ok": true, "changes": 3}
INSERT INTO users (name, email) VALUES ('Al', 'a@X.ORG');
{"ok": false, "error": {"code": "unique_violation", "message": "UNIQUE constraint failed: users.email", "line": 4, "column": 1, "hint": "table users already has a row with users.email = \"a@X.ORG\""}}
SELECT name, count(*) FROM users GROUP BY name ORDER BY name;
{"ok": true, "columns": ["name", "count(*)"], "rows": [["alice", 2], ["Bob", 1]]}
SELECT 'abc  ' = 'abc' COLLATE RTRIM, 'ABC' < 'abd' COLLATE NOCASE;
{"ok": true, "columns": ["'abc  ' = 'abc' COLLATE RTRIM", "'ABC' < 'abd' COLLATE NOCASE"], "rows": [[1, 1]]}
```

### Triggers

`CREATE [TEMP] TRIGGER [IF NOT EXISTS] name [BEFORE | AFTER | INSTEAD OF]
INSERT | DELETE | UPDATE [OF column, …] ON table [FOR EACH ROW]
[WHEN condition] BEGIN statement; … END;` as in SQLite, with `NEW.column`,
`OLD.column` and `RAISE(IGNORE)`, `RAISE(ABORT | FAIL | ROLLBACK, message)`:

```sql
CREATE TABLE stock (item TEXT PRIMARY KEY, qty INTEGER);
CREATE TABLE audit (n INTEGER PRIMARY KEY, what TEXT);
CREATE TRIGGER stock_low AFTER UPDATE OF qty ON stock WHEN new.qty < 3 AND old.qty >= 3 BEGIN
  INSERT INTO audit(what) VALUES (new.item || ' is low: ' || new.qty);
END;
CREATE TRIGGER stock_check BEFORE UPDATE ON stock BEGIN
  SELECT RAISE(ABORT, 'not enough in stock') WHERE new.qty < 0;
END;
INSERT INTO stock VALUES ('tea', 5), ('rice', 9);
UPDATE stock SET qty = qty - 4;
SELECT what FROM audit;
-- {"ok": true, "columns": ["what"], "rows": [["tea is low: 1"]]}
UPDATE stock SET qty = qty - 4;
-- {"ok": false, "error": {"code": "check_violation", "message": "not enough in stock", "line": 12, "column": 1, "hint": "trigger stock_check on stock refused the row with RAISE; see its text in minidb_schema"}}
```

- A statement and all its triggers are one change: they are kept or undone
  together. The newest trigger runs first; `changes()` counts the
  statement's own rows, `total_changes()` those of triggers, too.
- A trigger does not start itself again (SQLite's default,
  `recursive_triggers` off); others may start each other 1000 levels deep.
  Rows that `OR REPLACE` deletes start no `DELETE` triggers (same default).
- `INSTEAD OF` triggers make a view accept `INSERT`, `UPDATE` (also
  `UPDATE … FROM`) and `DELETE`.
- As in SQLite a subquery in `SET` that does not depend on the row runs once
  for the statement: `UPDATE t SET n = (SELECT max(n) + 1 FROM t)` gives all
  rows the same number, with triggers and without. One that does depend on it
  sees what the rows before and their triggers have changed.
- `minidb_schema` lists them (`type` = `trigger`), `--describe` under their
  table; `DROP TRIGGER [IF EXISTS] name`, or with the table.
- A table with triggers for a statement is changed row by row (about 2 µs a
  row and trigger statement); tables without cost nothing.
- `ALTER TABLE … RENAME TO / RENAME COLUMN` change the names in all triggers;
  a column that a trigger reads cannot be dropped. A trigger that names
  what is not there fails the statement before anything is changed, also
  when its `WHEN` would not hold.
- `CREATE TEMP TRIGGER` on a stored table: see the next section.

### TEMP tables, views and triggers

`CREATE TEMP TABLE` (also `CREATE TABLE temp.t`, `AS SELECT`, `USING fts5`),
`CREATE TEMP VIEW` and `CREATE TEMP TRIGGER` make something of the session's
own: a process, or a client of the server. Nobody else sees it, and it is gone
when the session ends:

```sql
CREATE TABLE orders (id INTEGER PRIMARY KEY, total REAL);
CREATE TEMP TABLE seen (id INTEGER, was REAL);
CREATE TEMP TRIGGER watch AFTER UPDATE ON orders BEGIN INSERT INTO seen VALUES (old.id, old.total); END;
INSERT INTO orders VALUES (1, 9.5), (2, 20);
UPDATE orders SET total = 10 WHERE id = 1;
SELECT * FROM seen;
-- {"ok": true, "columns": ["id", "was"], "rows": [[1, 9.5]]}
SELECT type, name, tbl_name FROM sqlite_temp_schema;
-- {"ok": true, "columns": ["type", "name", "tbl_name"], "rows": [["table", "seen", "seen"], ["trigger", "watch", "orders"]]}
```

- Changes to them write nothing to the file, take no write lock and so wait
  for nobody. They take part in the session's transactions, have indexes,
  vector indexes and foreign keys like others, and stay over `USE BRANCH`.
- `sqlite_temp_schema` (also `temp.sqlite_schema`) lists them;
  `sqlite_schema` and `minidb_schema` do not.
- Stored views and triggers do not see them ("no such table: main.seen"), as
  in SQLite: only TEMP ones do.
- TEMP triggers on a stored table run before its own, in the order they were
  made.
- Not as in SQLite: a TEMP table cannot have the name of a stored table that
  is there; if another session makes a stored table of that name later, the
  TEMP one goes.

### Foreign keys

`REFERENCES parent [(column)]` after a column, or `FOREIGN KEY (a, b)
REFERENCES parent [(x, y)]` after the columns, with `ON DELETE` and `ON
UPDATE` `CASCADE | SET NULL | SET DEFAULT | RESTRICT | NO ACTION` and
`DEFERRABLE INITIALLY DEFERRED`. As in SQLite they are enforced only after
`PRAGMA foreign_keys = ON`, which each connection (or run of `minidb`) says for
itself, outside a transaction:

```sql
PRAGMA foreign_keys = ON;
CREATE TABLE authors(id INTEGER PRIMARY KEY, name TEXT);
CREATE TABLE books(id INTEGER PRIMARY KEY, title TEXT, author_id INTEGER REFERENCES authors(id) ON DELETE CASCADE);
INSERT INTO authors VALUES (1, 'Le Guin'), (2, 'Lem');
INSERT INTO books VALUES (1, 'The Dispossessed', 1), (2, 'Solaris', 2), (3, 'Fiasco', 2);
INSERT INTO books VALUES (4, 'Unknown', 9);
-- {"ok": false, "error": {"code": "check_violation", "message": "FOREIGN KEY constraint failed", "line": 6, "column": 1, "hint": "a row of books would have author_id = 9, but authors has no such row by its column id: insert that first, or delete or change the row of books"}}
DELETE FROM authors WHERE id = 2;
SELECT title FROM books;
-- {"ok": true, "columns": ["title"], "rows": [["The Dispossessed"]]}
```

- The parent's columns must be its `PRIMARY KEY` or `UNIQUE` together (else
  the first change of a key of either table says `foreign key mismatch`); a row with a
  `NULL` among its own columns refers to nothing.
- Checked when the statement is over (so a statement may insert a child
  before its parent), `RESTRICT` at once, `DEFERRABLE INITIALLY DEFERRED` at
  `COMMIT`: if that fails, the transaction stays open. `PRAGMA
  defer_foreign_keys = ON` puts off all checks until the end of this transaction.
- What `ON DELETE` and `ON UPDATE` do goes from table to table (also through
  a table that refers to itself: a tree goes with its root, up to 1000 levels
  deep), starts triggers, and is undone with the statement if that fails.
  `changes()` does not count it, `total_changes()` does.
- `DROP TABLE` first deletes the rows of a table that others refer to, with
  the same actions and checks.
- An index on the referring column makes deleting and changing parents fast;
  `minidb` makes one in memory when it is asked for often.
- `PRAGMA foreign_key_list(t)` and `PRAGMA foreign_key_check[(t)]` (rows that
  refer to nothing: table, rowid, parent, number of the foreign key), also as
  `pragma_foreign_key_list('t')` and `pragma_foreign_key_check`. `--describe`
  lists a table's foreign keys. Tables made before 2026-12-24 have lost theirs
  (they were read, but not kept).
- One lookup per row and key; what `ON DELETE` and `ON UPDATE` do is done for
  all rows of a table at once where that comes to the same (200,000 rows, 2
  keys each: 0.12 s to insert; a tree of 100,000 rows: 15 ms to delete), else row
  by row: with triggers, foreign keys of several columns, two ways to one table.

## Requests and parameters (`--requests`)

`./minidb --requests [PATH]` reads one JSON object per line and answers
each with one line, as `--json` does:

- `{"sql": "…", "params": [...]}`: one statement; `params` is a list for
  `?` and `?NNN` or an object for `:name`, `@name`, `$name` (keys with or
  without the prefix). Values as in the output: numbers, strings, `null`,
  `{"blob": "hex"}`, `{"vector": [...]}`. Parameters become literals of
  the statement (so indexes and the vector search use them as usual).
- `{"sql": "…", "many": [[...], ...]}`: once per set, all or nothing (a
  transaction, or a savepoint inside an open one); answers the total
  `changes` or the first error.
- `{"prepare": "name", "sql": "…"}` checks the statement now (names are
  bound, a query is run without rows; answer `{"ok": true}`);
  `{"run": "name", "params"|"many": …}` runs it; `{"close": "name"}`
  forgets it. A prepared statement is parsed once; its names are looked up
  at each run, so schema changes are picked up (a dropped table gives its
  error). 300,000 lookups by key take about 0.3 s this way and 0.5 s with
  the SQL text in each request; an `INSERT` of one row with `many` sets
  runs as one statement (100,000 rows: 0.05 s).
- One text can serve optional filters: with the values in place, `WHERE
  (:cat IS NULL OR cat = :cat)` and `cat = coalesce(:cat, cat)` are planned
  as `cat = 7` (an index, a search among the rows of that category) or as
  no condition at all, whatever is given.
- A line that is not a valid request answers `syntax_error`.

A statement with parameters but without values (also in SQL text) fails
with `wrong_argument_count`, as does a `params` list whose length differs
from the number of parameters.

```
$ printf '%s\n' '{"sql": "CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, emb VECTOR(2))"}' \
    '{"sql": "INSERT INTO t VALUES (?, ?, ?)", "many": [[1, "ann", {"vector": [1, 0]}], [2, "bob", {"vector": [0, 1]}]]}' \
    '{"prepare": "byid", "sql": "SELECT name FROM t WHERE id = :id"}' '{"run": "byid", "params": {"id": 2}}' \
    '{"sql": "SELECT id FROM t ORDER BY vec_distance_l2(emb, ?) LIMIT 1", "params": [{"vector": [0.9, 0.1]}]}' | ./minidb --requests
{"ok": true, "changes": 0}
{"ok": true, "changes": 2}
{"ok": true}
{"ok": true, "columns": ["name"], "rows": [["bob"]]}
{"ok": true, "columns": ["id"], "rows": [[1]]}
```

## Server (`./minidb serve`)

`./minidb serve PATH` makes one database file available to many clients
at once. It listens on the Unix socket `PATH.sock` (or `--socket FILE`;
only its owner may connect, mode 0600) and with `--listen HOST:PORT`
(`[::1]:5000` for IPv6, port 0 = a free one) also on TCP. When it is ready
it prints one line:

```
$ MINIDB_TOKEN=s3cret ./minidb serve shop.db --listen 127.0.0.1:0
{"ok": true, "listening": ["shop.db.sock", "127.0.0.1:44623"]}
```

Clients send the requests of the previous section, one JSON object per
line, and get one answer line each; several requests may be sent without
waiting. TCP clients first send `{"auth": "<token>"}` with the value of the
server's environment variable `MINIDB_TOKEN` (`--listen` is refused
without it); any other first request gets `not_authorized` and the
connection is closed. There is no encryption: use an SSH tunnel or a TLS
proxy.

```
{"prepare": "find", "sql": "SELECT name FROM users WHERE id = ?"}
{"ok": true}
{"run": "find", "params": [2]}
{"ok": true, "columns": ["name"], "rows": [["Linus"]]}
```

- Each connection is a session of its own, like a separate program (see
  "Several programs on one file"): its own transaction, branch, prepared
  statements and `PRAGMA vector_recall`. A connection that closes in the
  middle of a transaction has it rolled back.
- Statements of different connections run in parallel. Tables, column
  copies, vector and keyword indexes, the text models and recent
  `embed()` results are in memory once, for all connections.
- Commits that arrive at the same time are made durable together (one
  sync); each is confirmed only when it is durable.
- Other programs (`./minidb --json PATH`) may use the same file while the
  server runs.
- `SELECT * FROM minidb_sessions;` lists the open connections:

```
{"sql": "SELECT * FROM minidb_sessions"}
{"ok": true, "columns": ["id", "branch", "in_transaction", "statements", "idle_ms"], "rows": [[1, "main", 1, 3, 3], [2, "main", 0, 2, 0]]}
```

- Connections beyond `--max-connections` (default 64) get the error
  `too_many_connections` and are closed.
- `SIGTERM` (or Ctrl-C) stops the server: running statements finish, open
  transactions are rolled back, the socket file is removed, exit code 0.
  A socket file left behind by a killed server is replaced at the next
  start.

## Vectors

`VECTOR(n)` columns hold n 32-bit floats. Write them as JSON text
(`'[1, 0, 0]'`) or with `vector('[…]')`.

| Function | Result |
|---|---|
| `vector(text)` | the vector |
| `vec_dims(v)` | number of dimensions |
| `vec_to_json(v)` | `'[0.9,0.1,0]'` |
| `vec_distance_cosine(a, b)` | 1 − cosine similarity (NULL for a zero vector) |
| `vec_distance_l2(a, b)` | Euclidean distance |
| `read_vectors('file.f32', dims)` in `FROM` | rows `(n, v)` from raw little-endian floats |

```
CREATE TABLE items (id INTEGER PRIMARY KEY, label TEXT, emb VECTOR(3));
INSERT INTO items VALUES (1, 'a', '[1, 0, 0]'), (2, 'b', '[0.9, 0.1, 0]'), (3, 'c', '[0, 0, 1]');
SELECT id, round(vec_distance_cosine(emb, vector('[1, 0, 0]')), 4) AS d FROM items ORDER BY d LIMIT 2;
{"ok": true, "columns": ["id", "d"], "rows": [[1, 0.0], [2, 0.0061]]}
INSERT INTO items VALUES (4, 'd', '[1, 2]');
{"ok": false, "error": {"code": "vector_dimension_mismatch", "message": "column emb expects 3 dimensions, got 2", "line": 6, "column": 35, "hint": "expected 3 dimensions, got 2"}}
```

`CREATE VECTOR INDEX name ON table (column) METRIC cosine|l2 [USING
method] [WITH (option = value, …)]` creates a vector index; `DROP INDEX`
removes it. Methods:

- `ivf_rank` (default since 2026-12-22): the lists of `ivf_est` (below),
  read as far; below recall 1 and without a filter the codes' error
  bounds are trusted only to a scale measured on 40 rows of the table used
  as queries (when the index is made, for targets 0.95 and 0.99; other
  targets at their first search; again when the table has changed by a
  quarter), the rows are ranked by their codes and the best few get exact
  distances first, then those whose bounds could still beat the k-th: on
  the benchmark's 1,000,000 vectors searches at 0.95 and 0.99 take about a
  quarter less time than `ivf_est`'s; making the index takes 30–90 ms
  more (200,000–1,000,000 rows). With a filter, or at target 1, it
  searches as `ivf_est`.
- `ivf_est`: the vectors are clustered (about 2·√n lists). A
  query `ORDER BY vec_distance_cosine|l2(col, constant) LIMIT k` (the
  index's column and metric, ascending) reads the lists in the order of
  what may be in them, first short codes of 1 and 3 bits per dimension,
  then the vectors of the rows still in the race. At recall target 1 it
  stops when no list can hold a closer row, so the answer is exactly the
  full scan's; below, as soon as the number of the k nearest rows expected
  in the lists left out is small enough for the target. `WHERE` terms are
  tested on the way. A filter that keeps under ~5% of the rows of a
  smaller table is applied first instead. An index on the filter's
  column finds the rows where it leaves few (2,048 + 1/200 of the
  table); a wider range goes by the lists, as without that index. Creating the index takes
  20–70 ms for 200,000 to 1,000,000 vectors that were loaded by large
  `INSERT`s (these cluster them, see below), else about 0.2 s and 1.4 s.
  Inserts, updates and deletes are picked up row by row by the next query.
- `ivf` (`METRIC cosine USING ivf`): the same lists, always read until no
  other can hold a closer row: exact at every target, slower when a query
  is far from all clusters.
- `ivf_probe`: below recall 1 a query reads only the nearest nprobe lists,
  nprobe chosen from a recall curve measured when the index is made.
- `flat`: no index data; every query scans.

`PRAGMA vector_recall = r;` (0.5 to 1, or `'exact'` = 1; at start
`MINIDB_VECTOR_RECALL`, default 0.95) sets the share of the true nearest
rows that searches with an index find on average, for the rest of the run;
`PRAGMA vector_recall;` returns it. `EXPLAIN QUERY PLAN` names the index,
its method, the target and what was read, also when the index is not used
and why:

```
CREATE TABLE items (id INTEGER PRIMARY KEY, grp INTEGER, emb VECTOR(3));
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 50000) INSERT INTO items SELECT x, x % 100, vector('[' || (x % 1009) || ', ' || (x % 877) || ', ' || (x % 97) || ']') FROM c;
CREATE VECTOR INDEX items_emb ON items (emb) METRIC cosine;
EXPLAIN QUERY PLAN SELECT id FROM items WHERE grp > 7 ORDER BY vec_distance_cosine(emb, vector('[1, 2, 3]')) LIMIT 10;
{"ok": true, "columns": ["id", "parent", "notused", "detail"], "rows": [[2, 0, 0, "VECTOR TOP 10 BY vec_distance_cosine ON items.emb USING VECTOR INDEX items_emb (method ivf_rank, recall target 0.95; approximate search: at most 0.0833 of the 10 nearest expected in the lists left out: 8 of 447 lists, 300 rows)"], [3, 0, 0, "USE TEMP B-TREE FOR ORDER BY"]]}
PRAGMA vector_recall = 'exact';
EXPLAIN QUERY PLAN SELECT id FROM items ORDER BY vec_distance_cosine(emb, vector('[1, 2, 3]')) LIMIT 10;
{"ok": true, "columns": ["id", "parent", "notused", "detail"], "rows": [[2, 0, 0, "VECTOR TOP 10 BY vec_distance_cosine ON items.emb USING VECTOR INDEX items_emb (method ivf_rank, recall target 1 (exact); exact search: 1 of 447 lists, 42 rows)"], [3, 0, 0, "USE TEMP B-TREE FOR ORDER BY"]]}
DROP INDEX items_emb;
EXPLAIN QUERY PLAN SELECT id FROM items ORDER BY vec_distance_cosine(emb, vector('[1, 2, 3]')) LIMIT 10;
{"ok": true, "columns": ["id", "parent", "notused", "detail"], "rows": [[2, 0, 0, "VECTOR TOP 10 BY vec_distance_cosine ON items.emb: exact search in clusters made while loading, no vector index: 1 of 447 lists, 42 rows"], [3, 0, 0, "USE TEMP B-TREE FOR ORDER BY"]]}
```

Without an index, a table that got 16,384 or more vectors by `INSERT`s of
many rows has clusters anyway (method `clusters`: made at the end of such
an `INSERT`, which takes 12–30% longer for it), and exact searches read
only those that can hold a closer row: about 0.3 ms instead of 2.5 ms for
200,000 × 384. A vector index made later takes them over. (So an index is
hardly faster than no index here; it matters for the metric L2, for
queries far from the data, and for new processes, which find it in the
file.)

Other scans keep the best k rows without sorting the whole table: `ORDER BY distance
LIMIT k` with
16,384 or more candidate rows it first reads an 8-bit copy of the column
(method `sq8`: a quarter of the vector bytes in memory, kept up to date
row by row; built by an `INSERT` of 16,384+ rows, or else on the first
such query: about 50 ms for 200,000 × 384): each row gets a lower and an
upper bound of its distance, and only the rows whose lower bound can
still reach the k-th best upper bound get their exact distance, so the
answer is exactly the full scan's. On processors with AVX-512 VNNI a
4-bit copy (another eighth of the vector bytes) is read first, and only
rows whose 4-bit bound can still make the top k are read in 8 bits (a
query far from all rows skips that step). At 200,000 × 384 an exact
top-10 takes about 2.5 ms instead of 25 ms for the full scan. A `WHERE`
that keeps 512 to 16,383 rows reads the 8-bit copy too when the column
has one already (so a 1% filter over 200,000 rows reads 2,000 copies of
384 bytes instead of 2,000 vectors of 1,536). Smaller scans and
`MINIDB_VECTOR_SCAN=f32` compute every distance on all cores.

Rows whose vector is still missing (NULL, or all zeros for cosine) cost a
search nothing, with or without an index, but their distance is NULL, which
sorts before all others: write `WHERE emb IS NOT NULL ORDER BY distance`,
or `ORDER BY distance NULLS LAST`, to leave them out or put them last.

A search is approximate only as `PRAGMA vector_recall` says and only where
the query itself has `ORDER BY` the distance and a `LIMIT`; scores such as
`1 - distance`, `row_number() OVER (ORDER BY distance)` and `min(distance)`
by groups use the index for an exact answer. So does `WHERE distance < 0.3`
(also `1 - distance > 0.7`, or `BETWEEN` two numbers). In a new process, which
has the index but not the rows, the short codes stored with it say between
which two numbers each distance lies, and only the rows that may count are
read (200,000 vectors of 256 numbers, where the clusters overlap: 5–9 ms for
such scores, groups and ranges instead of 65–220). Without an index, or where it
is no help, the first two searches of a new process take all distances from the
file on all cores (33 ms on two), further ones read the table into memory.
Write such questions as they come; these forms go through searches, too, and
their answers are exact:

```sql
-- the best chunk of each document
SELECT doc_id, min(vec_distance_cosine(v, '[1, 0]')) AS d FROM chunks GROUP BY doc_id ORDER BY d LIMIT 10;
-- the three nearest chunks of each language (a few groups)
SELECT * FROM (SELECT c.id, d.lang, row_number() OVER (PARTITION BY d.lang ORDER BY vec_distance_cosine(c.v, '[1, 0]')) AS rn
               FROM chunks c JOIN docs d ON d.id = c.doc_id) WHERE rn <= 3;
-- newer documents, or those in one language, a little nearer
SELECT c.id FROM chunks c LEFT JOIN docs d ON d.id = c.doc_id
ORDER BY vec_distance_cosine(c.v, '[1, 0]') * CASE d.lang WHEN 'en' THEN 0.9 ELSE 1 END LIMIT 10;
-- documents like number 5
SELECT b.doc_id, min(vec_distance_cosine(a.v, b.v)) AS d FROM chunks a JOIN chunks b ON b.doc_id <> a.doc_id
WHERE a.doc_id = 5 GROUP BY b.doc_id ORDER BY d LIMIT 10;
```

With 200,000 chunks of 256 numbers in 25,000 documents they take 2-10 ms, the
last one 19 (8 searches), on two cores; as the first query of a process 7-35 ms.

`EXPLAIN QUERY PLAN` shows for example `VECTOR TOP 10: 4-bit bounds
kept 3415 of 197952 rows, int8 bounds kept 204 of 200000 for exact
distances` (or `int8 bounds kept m of n rows for exact distances`). Calls with constant arguments (such as
`vector('…')` or `embed('…')` in the query) are computed once per statement,
and so is a constant text vector written without `vector()`
(`vec_distance_cosine(emb, '[0.1, 0.2, 0.3]')`).

## Text models and `embed()`

Models live in `models/` next to the program, or in the folder named by
`MINIDB_MODELS`. Each subfolder with a `model.safetensors` is a model named
after the folder; everything else (kind, size, tokenizer, pooling, token
limit) is read from its files.

```
SELECT name, kind, dims, max_tokens, is_default FROM minidb_models;
{"ok": true, "columns": ["name", "kind", "dims", "max_tokens", "is_default"], "rows": [["minilm", "transformer", 384, 256, 1], ["potion", "static", 256, 512, 0]]}
```

`minidb_models` also has `fingerprint`, a 64-bit checksum of the weights
file. `embed(text [, model [, purpose]])` returns the text's vector
(`embed(NULL)` is NULL). `transformer` models (BERT type: WordPiece
tokenizer, encoder, mean/CLS/max pooling, normalization) and `static`
models (model2vec: mean of word-piece vectors) are supported; as in
Hugging Face tokenizers, special tokens written in the text (`[MASK]`,
`[CLS]`, …, case-sensitive) count as those tokens. `purpose`
(`'query'` or `'document'`) puts the prompt a model defines for it in
`config_sentence_transformers.json` (`"prompts"`) before the text;
without `purpose` the `"default_prompt_name"` prompt is used if set; a
purpose without a prompt changes nothing (the two models here define
none; `tools/probe_prompts.py` checks it with a copy that does). Pooling's
`include_prompt: false` is not supported yet. Weights may be F32, F16 or
BF16.

`embed()` is a pure function of the model and the (prompted) text, so a
session keeps its recent results (the last 512 to 1024 texts per model,
texts up to 8 KB) and answers a repeated text without running the model
again: the same text twice in a statement, an uncorrelated subquery's
text on every row, or a query text embedded again later. The texts of
one statement are computed together on all cores (whole texts per core,
about 2.5x one text at a time): generated columns of an `INSERT` or
`UPDATE`, `embed()` in `UPDATE ... SET` and in `INSERT ... VALUES` rows,
and in a `SELECT` result or `ORDER BY` (64 rows at a time, so `INSERT
... SELECT ..., embed(body) FROM docs` too).

Generated columns make a plain `INSERT` enough:

```
CREATE TABLE docs (id INTEGER PRIMARY KEY, body TEXT, body_vec VECTOR(384) GENERATED ALWAYS AS (embed(body)) STORED);
INSERT INTO docs (body) VALUES ('my parcel never arrived'), ('the weather is sunny today'), ('where is my package?');
SELECT id, body FROM docs ORDER BY vec_distance_cosine(body_vec, embed('lost parcel')) LIMIT 2;
{"ok": true, "columns": ["id", "body"], "rows": [[1, "my parcel never arrived"], [3, "where is my package?"]]}
UPDATE docs SET body_vec = NULL;
{"ok": false, "error": {"code": "generated_column", "message": "cannot write to generated column \"body_vec\"", "line": 6, "column": 17, "hint": "docs.body_vec is computed from (embed(body, 'minilm')); write the columns it is computed from instead"}}
```

Generated columns (`[GENERATED ALWAYS] AS (expr) [STORED|VIRTUAL]`, any
expression) are computed on `INSERT` and recomputed by `UPDATE` when a
column they read changes. A column that calls `embed()` stores the model
it uses (the default is written in by name, as the hint above shows) and
the model's fingerprint. If that model later is missing or its weights
changed, writing the column gives `model_changed`; reading still works.

## Branches

Branches let you try changes and throw them away. Every database starts
with the branch `main`, and a session starts on `main` (or on the branch
given with `--branch`).

| Statement | Effect |
|---|---|
| `CREATE BRANCH name;` | new branch from the committed state of the current branch (inside a transaction: the state as of `BEGIN`) |
| `CREATE BRANCH name FROM other;` | new branch from branch `other` |
| `USE BRANCH name;` | the following statements use that branch; not allowed in a transaction (`transaction_error`) |
| `DROP BRANCH [IF EXISTS] name;` | deletes the branch; `main` and the current branch cannot be dropped (`transaction_error`) |
| `SELECT * FROM minidb_branches;` | one row per branch: `name`, `parent` (`NULL` for `main`) |

Changes on one branch never show on another (tables, rows, indexes and
vector indexes). `minidb_schema` and `--describe` show the current
branch. Creating a branch copies no rows: the tables of both branches
share them until one side changes. Branch statements are not part of a
transaction (`ROLLBACK` does not undo `CREATE BRANCH`). Names are
compared without regard to case.

```
CREATE TABLE notes(id INTEGER PRIMARY KEY, body TEXT);
INSERT INTO notes(body) VALUES ('keep'), ('also keep');
CREATE BRANCH trial;
USE BRANCH trial;
DELETE FROM notes WHERE id = 2;
SELECT * FROM notes;
{"ok": true, "columns": ["id", "body"], "rows": [[1, "keep"]]}
USE BRANCH main;
SELECT * FROM notes;
{"ok": true, "columns": ["id", "body"], "rows": [[1, "keep"], [2, "also keep"]]}
SELECT * FROM minidb_branches;
{"ok": true, "columns": ["name", "parent"], "rows": [["main", null], ["trial", "main"]]}
USE BRANCH trail;
{"ok": false, "error": {"code": "no_such_branch", "message": "no such branch: trail", "line": 10, "column": 12, "hint": "did you mean 'trial'? branches: main, trial"}}
```

In a database file every branch is stored with its tables, rows and
indexes; each statement on a branch is committed as on `main` (the
stage 6 rules on durability apply to every branch). A later session
starts on `main`, or on another branch with `--branch`:

```
$ printf "CREATE TABLE notes(id INTEGER PRIMARY KEY, body TEXT);\nINSERT INTO notes(body) VALUES ('keep'), ('also keep');\nCREATE BRANCH trial;\nUSE BRANCH trial;\nDELETE FROM notes WHERE id = 2;\n" | ./minidb --json notes.db
{"ok": true, "changes": 0}
{"ok": true, "changes": 2}
{"ok": true, "changes": 0}
{"ok": true, "changes": 0}
{"ok": true, "changes": 1}
$ printf "SELECT * FROM notes;\nSELECT * FROM minidb_branches;\n" | ./minidb --json --branch trial notes.db
{"ok": true, "columns": ["id", "body"], "rows": [[1, "keep"]]}
{"ok": true, "columns": ["name", "parent"], "rows": [["main", null], ["trial", "main"]]}
$ printf "SELECT * FROM notes;\nDROP BRANCH trial;\n" | ./minidb --json notes.db
{"ok": true, "columns": ["id", "body"], "rows": [[1, "keep"], [2, "also keep"]]}
{"ok": true, "changes": 0}
```

Space: `CREATE BRANCH` writes only the list of branches (one page); the
new branch shares every page of its source. A change on a branch writes
new copies of the pages it touches, so it costs space in proportion to
what changed (100 branches of a 50 MB file: the file did not grow; 2000
single-row updates on a branch of a 0.5 MB file: +0.5 MB). The pages of a
dropped branch are reused.

## Several programs on one file

Any number of `./minidb` processes may use one database file at the same
time, on the same branch or on different ones (on one machine; network
file systems are not supported).

- **Reading never waits.** A statement outside a transaction sees the
  newest committed state. Inside `BEGIN … COMMIT` every statement sees
  the state of the transaction's first statement, plus its own changes.
- **One writer at a time**, all branches together. A transaction holds
  the write lock from its first statement that changes something to its
  end. Another writer waits up to `MINIDB_BUSY_TIMEOUT` milliseconds
  (default 5000, 0 = not at all) and then gets `database_busy`; it can
  run the statement again, and a transaction stays open.
- **No lost updates.** When another program commits after a transaction
  has started reading, the transaction's first write fails with
  `write_conflict` and changes nothing: `ROLLBACK` and run the transaction
  again. A transaction that starts with a write never gets it, and neither
  does a statement outside a transaction.
- A killed program's uncommitted changes are gone and its lock is free at
  once. When another program drops the branch a session is on, the
  session's statements answer `no_such_branch` until `USE BRANCH`.

Two programs, A and B (with `MINIDB_BUSY_TIMEOUT=200`):

```
A BEGIN;
A UPDATE t SET v = 11 WHERE id = 1;
  {"ok": true, "changes": 1}
B SELECT v FROM t WHERE id = 1;
  {"ok": true, "columns": ["v"], "rows": [[10]]}
B UPDATE t SET v = 0 WHERE id = 2;
  {"ok": false, "error": {"code": "database_busy", "message": "the database is busy: another process is writing", "line": 2, "column": 1, "hint": "another process or connection holds the write lock (waited 200 ms); run the statement again"}}
B BEGIN;
B SELECT sum(v) FROM t;
  {"ok": true, "columns": ["sum(v)"], "rows": [[30]]}
A COMMIT;
B UPDATE t SET v = 0 WHERE id = 2;
  {"ok": false, "error": {"code": "write_conflict", "message": "another process has changed the database since this transaction began", "line": 6, "column": 1, "hint": "ROLLBACK, then run the transaction again: it would overwrite changes it has not seen"}}
B ROLLBACK;
B SELECT sum(v) FROM t;
  {"ok": true, "columns": ["sum(v)"], "rows": [[31]]}
```

`PRAGMA integrity_check;` (or `quick_check`) checks the whole file (row trees, branches,
free pages) and the rows of the current branch (`NOT NULL`, unique keys and
indexes), and returns the row `ok`, or one row per problem, as
`non-unique entry in index i`. (Versions before 2026-12-23 14:45 UTC could
store duplicates in a unique index on expressions or a partial one when a
new process wrote to a table of more than 4096 rows: `REINDEX` does not
remove them, `DELETE` the rows that are too many.)

## Large databases

Opening a file reads two pages, whatever its size. Of a table with more
than 4096 rows a statement reads only what it needs, if that can be told
by rowid (`INTEGER PRIMARY KEY`) terms, an index, a vector index, a `LIMIT`
in rowid or index order, a `MATCH`, or a join by one of these from few rows: the
first query of a new process on a table of 1,000,000 rows (1.4 GB) takes
about 5 ms for a range of ids, an indexed lookup or an `INSERT`, `UPDATE`
or `DELETE` of single rows, and 0.4 s for an aggregate over all rows; a
keyword search with `ORDER BY rank LIMIT 10` in 200,000 documents 5–10 ms, and
the hybrid search of keywords and vectors (stage 8) about 5 ms.
When a session keeps asking, the table is read into memory, which makes
the following statements faster. In the server the first `INSERT`, `UPDATE`
or `DELETE` on a table that is not in memory reads it, with what its vector
and keyword searches need (1,000,000 rows of 1.4 GB: 2–4 s); the other
clients' queries go on with the file until that is done.

Column, vector and keyword indexes of such tables are stored in the file
after they were made (when no statement has come for 0.1 s, or at the end
of the run), and again when an eighth of the rows has changed. A keyword index
takes about half as much room there as the rows.

What the program keeps in memory (rows, indexes, copies of columns and
vectors) is limited by `MINIDB_MEMORY` (megabytes; default half of the
machine's memory or of the container's limit). What goes beyond it is
kept in an unnamed temporary file, which the system can write out.

A table's rows are read into memory when a statement first uses the
table; `SELECT … FROM t WHERE id = 5` (by rowid or `INTEGER PRIMARY KEY`)
on a table not in memory reads just that row. After another program's
commit only the parts of the file that changed are read again.

## Keyword search (FTS5)

`CREATE VIRTUAL TABLE name USING fts5(col [UNINDEXED], … [, tokenize =
'…'] [, prefix = '…'])` makes a keyword search table, as in SQLite.
Columns have no type and keep values as given; `rowid` works as in other
tables (also in `INSERT … (rowid, …)`), and `INSERT`, `UPDATE`, `DELETE`,
`DROP TABLE` and `ALTER TABLE … RENAME TO` work. `CREATE INDEX` and other
`ALTER TABLE` forms are refused. Tokenizers: `unicode61` (default; words,
case and accents ignored; options `remove_diacritics 0|1|2`,
`tokenchars`, `separators`) and `trigram` (`case_sensitive`,
`remove_diacritics`). fts5 tables are stored in database files.

```sql
CREATE VIRTUAL TABLE notes USING fts5(title, body, tag UNINDEXED);
INSERT INTO notes(rowid, title, body, tag) VALUES
  (10, 'Lost parcel', 'The parcel never arrived at the depot', 'support'),
  (11, 'Invoice', 'Parcels are billed per kilo', 'billing'),
  (12, 'Café opening', 'The new café opens on Monday', 'news');
SELECT rowid, title FROM notes WHERE notes MATCH 'parcel';
-- {"ok": true, "columns": ["rowid", "title"], "rows": [[10, "Lost parcel"]]}
SELECT rowid, title FROM notes WHERE notes MATCH 'parc* NOT lost';
-- {"ok": true, "columns": ["rowid", "title"], "rows": [[11, "Invoice"]]}
SELECT rowid FROM notes WHERE notes MATCH 'title:cafe OR "never arrived"';
-- {"ok": true, "columns": ["rowid"], "rows": [[10], [12]]}
SELECT rowid FROM notes WHERE body MATCH 'monday';   -- one column only
-- {"ok": true, "columns": ["rowid"], "rows": [[12]]}
SELECT rowid FROM notes WHERE notes MATCH 'support'; -- tag is UNINDEXED
-- {"ok": true, "columns": ["rowid"], "rows": []}
```

`MATCH` takes SQLite's full query syntax: words, `"phrases"`, `a + b`,
prefixes `parc*`, `^first`, `NEAR(a b, 5)`, column filters `col:`,
`{a b}:`, `-col:`, brackets, and `AND`, `OR`, `NOT` (upper case only;
neighbours without an operator are joined by AND, which binds tighter
than `NOT`, then `AND`, then `OR`). `t = 'query'` is the same as
`t MATCH 'query'`; the left side may be the table's name (also when it
has an alias: `FROM notes n … WHERE notes MATCH`), its alias, or one of its
columns. As in SQLite, `FROM t('query')` is the same as `FROM t
WHERE t MATCH 'query'` (in a `LEFT JOIN` the condition joins its `ON`):
`SELECT rowid, title FROM notes('parc*') ORDER BY rank;` gives
`{"ok": true, "columns": ["rowid", "title"], "rows": [[10, "Lost parcel"], [11, "Invoice"]]}`. A broken query is a `syntax_error` with what was
expected; an unknown column filter is `no_such_column`, an unknown
tokenizer `no_such_tokenizer` (each example run as the only line of its
input, after the `notes` table exists):

```sql
SELECT rowid FROM notes WHERE notes MATCH 'parcel AND';
-- {"ok": false, "error": {"code": "syntax_error", "message": "fts5: syntax error near \"\"", "line": 1, "column": 43, "hint": "expected a word, \"phrase\", column filter or '(', found the end of the query"}}
CREATE VIRTUAL TABLE bad USING fts5(x, tokenize = 'porter');
-- {"ok": false, "error": {"code": "no_such_tokenizer", "message": "no such tokenizer: porter", "line": 1, "column": 40, "hint": "available tokenizers: unicode61, trigram"}}
```

Ranking and highlighting work as in SQLite, with the same scores (checked
on thousands of random queries; `tools/fts_matchdiff.py --bm25`):
`bm25(t [, w1, w2, …])` is the BM25 score of the row for the query
(lower = better; optional weights per column, default 1.0), the hidden
column `rank` is `bm25(t)` (NULL without a `MATCH`), so `ORDER BY rank`
lists the best rows first (what `rank` is can be set: for the table, kept with
it, by `INSERT INTO notes(notes, rank) VALUES ('rank', 'bm25(10.0, 1.0)')`, for
one query by `… AND rank MATCH 'bm25(10.0, 1.0)'` or `FROM notes('query',
'bm25(10.0, 1.0)')`); `highlight(t, column_number, open, close)`
returns the column's text with each hit wrapped (neighbouring and
overlapping hits share one wrapping):

```sql
SELECT rowid, rank FROM notes WHERE notes MATCH 'parc*' ORDER BY rank;
-- {"ok": true, "columns": ["rowid", "rank"], "rows": [[10, -1.310880829015544e-06], [11, -1.0976138828633407e-06]]}
SELECT rowid, bm25(notes, 10.0, 1.0) AS score FROM notes WHERE notes MATCH 'parc* OR cafe' ORDER BY score;
-- {"ok": true, "columns": ["rowid", "score"], "rows": [[12, -1.0100374500467157], [10, -1.9584799437016187e-06], [11, -1.0976138828633407e-06]]}
SELECT highlight(notes, 1, '<b>', '</b>') FROM notes WHERE notes MATCH 'parcel OR "new cafe"';
-- {"ok": true, "columns": ["highlight(notes, 1, '<b>', '</b>')"], "rows": [["The <b>parcel</b> never arrived at the depot"], ["The <b>new café</b> opens on Monday"]]}
```

(Words in more than half of the rows get the tiny weight 1e-6, as in
SQLite, hence the small scores of this 3-row table.) Several `MATCH`
terms on one table count as one query joined by `AND` for `bm25`, `rank`
and `highlight`, as in SQLite:

```sql
SELECT rowid, highlight(notes, 1, '[', ']') FROM notes WHERE notes MATCH 'parcel' AND notes MATCH 'depot';
-- {"ok": true, "columns": ["rowid", "highlight(notes, 1, '[', ']')"], "rows": [[10, "The [parcel] never arrived at the [depot]"]]}
```

`snippet(t, column, open, close, ellipsis, max_tokens)` returns the part
of a text (at most `max_tokens` words) that shows the most hits, with
`ellipsis` where text was left out; column `-1` takes the best column:

```sql
SELECT rowid, snippet(notes, -1, '[', ']', '…', 4) FROM notes WHERE notes MATCH 'depot OR cafe';
-- {"ok": true, "columns": ["rowid", "snippet(notes, -1, '[', ']', '…', 4)"], "rows": [[10, "…arrived at the [depot]"], [12, "The new [café] opens…"]]}
```

The query may come from a row of another table (saved searches, a table of
topics); each finds its rows from the index, whichever table is written first:

```sql
CREATE TABLE topics (id INTEGER PRIMARY KEY, query TEXT);
INSERT INTO topics VALUES (1, 'parc*'), (2, 'cafe OR depot'), (3, 'kilo NOT parcels');
SELECT t.id, n.rowid, n.title FROM topics t JOIN notes n ON notes MATCH t.query ORDER BY t.id, n.rank;
-- {"ok": true, "columns": ["id", "rowid", "title"], "rows": [[1, 10, "Lost parcel"], [1, 11, "Invoice"], [2, 12, "Café opening"], [2, 10, "Lost parcel"]]}
SELECT t.id, count(n.rowid) FROM topics t LEFT JOIN notes n ON notes MATCH t.query GROUP BY t.id;
-- {"ok": true, "columns": ["id", "count(n.rowid)"], "rows": [[1, 2], [2, 2], [3, 0]]}
```

`ORDER BY rank LIMIT k` reads only the best rows, also with further
conditions (`AND rowid > 100`, `AND rowid IN (SELECT …)`, a join with the table
of the documents): the best rows are tested first, more only if too few pass.

### An index over another table's text

`content = 'table'` (and `content_rowid = 'column'`) makes the keyword table
an index over the text of another table, as in SQLite: `'rebuild'` fills it,
triggers keep it in step:

```sql
CREATE TABLE docs (id INTEGER PRIMARY KEY, title TEXT, body TEXT);
INSERT INTO docs VALUES (1, 'Harbour', 'Night train to Lisbon'), (2, 'Rail', 'The train was late');
CREATE VIRTUAL TABLE docs_fts USING fts5(title, body, content='docs', content_rowid='id');
INSERT INTO docs_fts(docs_fts) VALUES ('rebuild');
CREATE TRIGGER docs_ai AFTER INSERT ON docs BEGIN
  INSERT INTO docs_fts(rowid, title, body) VALUES (new.id, new.title, new.body);
END;
CREATE TRIGGER docs_ad AFTER DELETE ON docs BEGIN
  INSERT INTO docs_fts(docs_fts, rowid, title, body) VALUES ('delete', old.id, old.title, old.body);
END;
CREATE TRIGGER docs_au AFTER UPDATE ON docs BEGIN
  INSERT INTO docs_fts(docs_fts, rowid, title, body) VALUES ('delete', old.id, old.title, old.body);
  INSERT INTO docs_fts(rowid, title, body) VALUES (new.id, new.title, new.body);
END;
UPDATE docs SET body = 'The bus was late' WHERE id = 2;
INSERT INTO docs(title, body) VALUES ('Timetable', 'Trains and more trains; one train at noon');
SELECT d.id, d.title, snippet(docs_fts, 1, '[', ']', '…', 4) AS hit FROM docs_fts JOIN docs d ON d.id = docs_fts.rowid WHERE docs_fts MATCH 'train' ORDER BY rank;
-- {"ok": true, "columns": ["id", "title", "hit"], "rows": [[1, "Harbour", "Night [train] to Lisbon"], [3, "Timetable", "…one [train] at noon"]]}
```

The keyword table holds copies of the texts here (SQLite's reads the other
table each time): until `'rebuild'` or an `INSERT` it is empty, and without
the triggers it goes on showing the old text. `'delete-all'` empties it.
With `content = ''` the texts can still be read (SQLite's gives `NULL`).
The same triggers work for vectors: `INSERT INTO docs_vec(id, emb) VALUES
(new.id, embed(new.body))`; a generated column needs none.

SQLite's maintenance commands for fts5 tables are accepted (`optimize`,
`integrity-check`, `merge`, `automerge`, …) and have nothing to do: the
index always matches the table (so does `rebuild` on a table with its own
text); `rank` sets what the hidden column `rank` is (see above).

```sql
INSERT INTO notes(notes) VALUES ('optimize');
-- {"ok": true, "changes": 1}
INSERT INTO notes(notes) VALUES ('nosuch');
-- {"ok": false, "error": {"code": "syntax_error", "message": "unknown fts5 command: 'nosuch'", "line": 6, "column": 19, "hint": "expected one of optimize, rebuild, integrity-check, flush, merge, automerge, usermerge, crisismerge, deletemerge, pgsz, hashsize, secure-delete, delete, delete-all"}}
```

`WHERE t MATCH 'constant'` uses a posting index (word → rows and how
often each row holds the word, plus word pair → rows where the first
word stands right before the second, and how often), kept up to date as
rows are inserted and rebuilt in memory on the first query after other
changes: only rows holding the query's words are read and tested.
Queries made only of words and prefixes joined by `AND`, `OR` and `NOT`
(no `NEAR`, `^` or column filters), and a query that is one two-word
phrase, are answered and ranked from the index alone, without reading
the rows' text; longer phrases read only the rows where each word pair
occurs. 200 mixed `ORDER BY rank LIMIT 10` queries over 200,000 short
documents take about 0.03–0.04 s (single words and two-word phrases
about 0.05 ms each, prefixes and `a NOT b` with a very common `a` about
0.3 ms). Word pairs are found when a phrase first asks for them; once that
has cost half as much as all pairs of the table would (some hundred phrases),
all are made (`MINIDB_FTS_PAIRS=0` does without).
Weights per column (`bm25(t, 10.0, 1.0)`) cost about the same: a row's words
are only looked up in its columns if its rank could be among the best with all
hits in the heaviest column. Not yet: a top-k that skips rows without looking
at their counts at all.

A score of both kinds needs no detour through ranks:

```sql
SELECT c.id, d.title, 0.7 * vec_distance_cosine(c.e, '[1, 0]') + 0.3 * bm25(chunks_fts) AS score
FROM chunks_fts JOIN chunks c ON c.id = chunks_fts.rowid JOIN docs d ON d.id = c.doc_id
WHERE chunks_fts MATCH 'copper OR orbit' ORDER BY score LIMIT 3;
```

Joined by the rowid with the table of its texts, a search that finds many rows
is worked out as a condition and a value on that table's rows, in blocks, also
for sums and groups per document (`sum(-bm25(chunks_fts)) … GROUP BY c.doc_id`)
and with `snippet()` in the result: 26,000 hits in 96,000 chunks take 1.5-2 ms.

## Switchable methods

Some parts have several implementations ("methods"). `MINIDB_<AREA>=name`
picks one for a run; `minidb_methods` lists them.

```
SELECT area, name, is_default FROM minidb_methods;
{"ok": true, "columns": ["area", "name", "is_default"], "rows": [["vector_index", "ivf_rank", 1], ["vector_index", "ivf_est", 0], ["vector_index", "ivf", 0], ["vector_index", "ivf_probe", 0], ["vector_index", "flat", 0], ["vector_scan", "clusters", 1], ["vector_scan", "sq8", 0], ["vector_scan", "f32", 0], ["filter_scan", "columns", 1], ["filter_scan", "rows", 0], ["vector_text", "digits", 1], ["vector_text", "printf", 0], ["first_use", "ahead", 1], ["first_use", "lazy", 0], ["index_numbers", "idle", 1], ["index_numbers", "create", 0], ["distance", "scalar_f64", 0], ["distance", "avx2_f64", 0], ["distance", "avx512_f32b", 0], ["distance", "avx2_f32b", 1], ["embed_queries", "together", 1], ["embed_queries", "single", 0], ["embed", "bert_amx8", 1], ["embed", "bert_int8", 0], ["embed", "bert_amx", 0], ["embed", "bert_f32", 0], ["embed", "bert_f32_1thread", 0], ["embed", "bert_f32_erff", 0], ["commits", "wide", 1], ["commits", "grouped", 0], ["commits", "single", 0], ["text_index", "postings", 1], ["text_index", "scan", 0], ["row_write", "cells", 1], ["row_write", "values", 0], ["statements", "batched", 1], ["statements", "ahead", 0], ["statements", "parallel", 0], ["statements", "serial", 0]]}
```

| Variable | Methods |
|---|---|
| `MINIDB_VECTOR_INDEX` | `ivf_rank` (default: the ivf_est lists with the codes' bounds trusted to a calibrated scale below recall 1), `ivf_est` (clustered lists, read until the recall target is likely reached; exactly at target 1), `ivf` (the same lists read exactly at every target), `ivf_probe` (below recall 1 only the nearest nprobe lists, nprobe chosen per target and filter from a recall curve measured at build; EXPLAIN shows nprobe), `flat` (exact scan) |
| `MINIDB_FILTER_SCAN` | `columns` (default: a scan of 2,048+ rows whose `WHERE` starts with terms on columns and constants (`= <> < <= > >=`, `BETWEEN`, `IN` a list or a subquery's values, `IS [NOT] NULL`, `col % 10 = 3`, `coalesce(col, 0) = 1`, also joined by `OR` and `NOT`; texts by their first 16 bytes and a hash; also comparisons of columns and numeric expressions, `a * 2 > b`) tests them on contiguous copies of those columns, block by block, and visits only the rows they do not reject; expressions over one table, such as `json_extract(meta, '$.lang') = 'en'`, `lower(name) = 'x'` or `tags LIKE '%red%'`, get a copy of their values when a query works them out for most of the table, the 8 used last per table, and are then as fast as columns, also in aggregates, `GROUP BY`, `DISTINCT` and `ORDER BY … LIMIT` (a copy takes 32 bytes a row; it is made on all cores when a query needs the values of most rows); also the vector top-k's `WHERE`, the hybrid query's join filter, and `count`/`sum`/`total`/`avg`/`min`/`max` of plain columns over a whole table, an index/rowid range or a `WHERE` of such terms, without `GROUP BY` or with `GROUP BY` one or two of `col`, `col % n`, `col / n` on integer columns, or one text column; and `ORDER BY col … LIMIT k` on a numeric column no index leads with, which then visits only the rows that can make the first k), `stored` (the same without copies of the values of expressions), `rows` (every row is visited) |
| `MINIDB_LIST_CODES` | `centred` (default: the lists of a vector index keep with every row's 8-bit codes how much of what these miss lies along the list's centroid; an exact search then needs half as many exact distances), `int8` (the codes alone); the same rows either way |
| `MINIDB_INDEX_NUMBERS` | `idle` (default: what `CREATE VECTOR INDEX` measures on the lists that a bulk load of vectors has made is measured when no input has come for 100 ms after the load, so the index is there at once; it has the same numbers either way), `create` (the statement measures) |
| `MINIDB_FIRST_USE` | `ahead` (default: when no input has come for 100 ms after rows changed, the copies of number and text columns that filters and `GROUP BY` test are made for tables of 32,768+ rows, 20 bytes a row and column), `lazy` (by the first statement that needs them) |
| `MINIDB_STATEMENTS` | `batched` (default: as `ahead`, and the answers of `SELECT`s that run side by side are written in batches, at most `MINIDB_STATEMENTS_BATCH`, default 64, or after `MINIDB_STATEMENTS_BATCH_US` microseconds, default 4000, and at once when nothing waits), `ahead` (as `parallel`, and statements of 4 KB or more that are not `SELECT`s, such as `INSERT`s of many rows, are parsed by a second thread while the ones before them run; `MINIDB_STATEMENTS_AHEAD_MIN` changes the 4096 bytes, 0 = every statement), `parallel` (`--json` with 2 or more threads: `SELECT`s that wait in the input one after the other run on all cores at once when the recent ones took 20 µs or more; answers are printed in input order, any other statement runs alone after all before it; `MINIDB_STATEMENTS_MIN_US` changes the 20, 0 = always; `MINIDB_STATEMENTS_TRACE=1` prints at the end what was done), `serial` (one statement after the other) |
| `MINIDB_WORKER_WAKE` | `kernel` (default: a thread that runs `SELECT`s side by side with the main one wakes on the core the system chooses), `apart` (Linux: after a wait for input each is sent to a core of its own, which it may leave as soon as it runs), `early` (and the first `SELECT`s of a program that wait together run side by side at once) |
| `MINIDB_ROW_WRITE` | `cells` (default: a commit writes each changed row as the finished cell of a page), `values` (its values first, the cell made of them); the files are the same |
| `MINIDB_COMMITS` | `wide` (default: waiting changes share a sync, see "JSON output"; in the server commits of all connections do, whatever the method), `grouped` (only short ones: 1 ms, 16 KB), `single` (a sync for each) |
| `MINIDB_VECTOR_TEXT` | `digits` (default: the numbers of a vector in an answer or a text are written by integer arithmetic), `printf` (by the C library); the same bytes, 3-16 times slower |
| `MINIDB_VECTOR_SCAN` | `clusters` (default: large `INSERT`s cluster the vectors, exact cosine searches without an index read only the clusters that can hold a closer row; else as `sq8`), `sq8` (scans of 16,384+ rows bound every distance from an 8-bit copy of the column and compute exact distances only for rows that can make the top k), `f32` (every exact distance) |
| `MINIDB_DISTANCE` | `neon_f32b` (default on ARM64), `avx2_f32b` (default when the CPU has AVX2+FMA: cosine products and L2 squared differences summed in 32-bit floats over blocks of 32 values, the blocks in 64-bit; distances within ~1e-8 relative of the 64-bit loops), `avx512_f32b` (the same with AVX-512, 16 lanes; no faster here), `avx2_f64` (64-bit sums), `scalar_f64` (reference loop) |
| `MINIDB_EMBED` | `bert_amx8` (default: on processors with AMX the matrix products run on AMX tiles in 8 bits, attention in bf16; vectors within cosine 0.997 of the reference, 0.9996 on average; a model for which 8 bits are too coarse runs as `bert_amx`; on processors without AMX it is `bert_int8`; on ARM64 with bf16 matrix products attention stays in bf16), `bert_int8` (the same 8-bit products with the vector instructions: AVX-512 VNNI, AVX-VNNI, AVX2, ARM64's matrix products (I8MM) or else ARMv8.2's dot products, attention in f32: a short text takes as long as on tiles (AVX2: 1.6 times), 100-word texts 2.2 (VNNI) to 5 times (AVX2) as long, 3.5–8 times faster than `bert_f32`; worst cosine 0.997), `bert_amx` (all products in bf16 with f32 sums: half as fast, cosine 0.99997; ~8x faster than `bert_f32`; with AVX-512 BF16 but no AMX the same bf16 products use `vdpbf16ps`, ~1.6x faster than `bert_f32`; elsewhere it is `bert_f32`), `bert_f32` (the texts of one `INSERT`/`UPDATE` on all cores (`MINIDB_THREADS`), one text per thread at a time; a single text splits its big products over the cores; AVX2 GELU), `bert_f32_1thread`, `bert_f32_erff` (GELU with the C library's `erff`). `MINIDB_EMBED_THREADS=n` sets the number of threads (for tests) |
| `MINIDB_EMBED_QUERIES` | `together` (default: the texts that `embed('…')` calls of several waiting `SELECT`s name are made in one batch by the first that asks, others help or wait), `single` (each call makes its own); the same vectors |
| `MINIDB_TEXT_INDEX` | `postings` (default: fts5 tables keep a word → rows index, kept up to date row by row and stored in the file; `MATCH` reads only the rows that hold the query's words, `bm25` takes its word statistics from it), `scan` (every `MATCH` tokenizes every row) |
| `MINIDB_MODELS` | the models folder (not a method; default `models/` next to the program, else `models/` in the current folder) |
| `MINIDB_BUSY_TIMEOUT` | milliseconds a write waits for another program's write lock before `database_busy` (not a method; default 5000, 0 = don't wait) |
| `MINIDB_TOKEN` | the token TCP clients of `./minidb serve --listen` must send (not a method) |
| `MINIDB_THREADS` | the most threads the program uses at once: vector search, index builds and the text models (not a method; default: every core this process may use, no fixed limit) |
| `MINIDB_MEMORY` | megabytes of rows, indexes and copies kept in memory (not a method; default half of the machine's memory, or of the container's limit); what goes beyond it is kept in an unnamed temporary file next to the database (else in `TMPDIR` or `/tmp`) that disappears with the process |
| `MINIDB_EMBED_COPY` | `1`: copy F32 weights at load instead of reading them from the file mapping until the first batch (not a method) |
| `MINIDB_EMBED_BATCH_ROWS` | rows per forward pass when an `INSERT`/`UPDATE` embeds several texts (default 512: texts are stacked until a pass has that many tokens; `0`: one text per pass); the vectors are the same either way (not a method) |

## Error codes

Every error has `code`, `message`, `line`, `column` and `hint` (a
generic one for its code when nothing more specific is known). Unknown
tables, columns, functions, indexes and branches suggest the closest name (2 edits or fewer)
and list the valid names. A misspelled `FROM` is reported where it is:

```
SELECT * FORM t;
{"ok": false, "error": {"code": "syntax_error", "message": "near 'FORM': syntax error", "line": 1, "column": 10, "hint": "expected FROM, found 'FORM'"}}
```

Words, operators and functions of other databases (PostgreSQL, MySQL, SQL
Server, pgvector, sqlite-vec: some 300 names) get how the same is said here:

```
SELECT * FROM t WHERE name ILIKE 'a%';
{"ok": false, "error": {"code": "syntax_error", "message": "near 'ILIKE': syntax error", "line": 1, "column": 28, "hint": "expected end of statement, found 'ILIKE'; LIKE ignores the case of ASCII letters already"}}
SELECT now();
{"ok": false, "error": {"code": "no_such_function", "message": "no such function: now", "line": 2, "column": 8, "hint": "datetime('now') is the time as 'YYYY-MM-DD HH:MM:SS' (UTC), date('now') the day, unixepoch() its seconds; as a DEFAULT: CURRENT_TIMESTAMP; did you mean pow()?"}}
```

As in SQLite, names are checked for the whole statement, also inside
subqueries that never run (here `t` is empty, so the `IN` list is never
needed). The one exception is SQLite's own: below `… AND 0` (a literal
integer 0), names are not checked.

```
CREATE TABLE t (id INTEGER PRIMARY KEY, x);
CREATE TABLE u (id INTEGER PRIMARY KEY, y);
SELECT id FROM t WHERE x IN (SELECT yy FROM u);
{"ok": false, "error": {"code": "no_such_column", "message": "no such column: yy", "line": 3, "column": 37, "hint": "did you mean 'y'? columns of u: id, y"}}
```

 Codes in use (the SPEC's table, plus `no_such_index` for `DROP INDEX`
of a missing index): `syntax_error` (also malformed vector text, bad
`read_vectors()` arguments, a duplicate column name and a column `ALTER
TABLE … DROP COLUMN` may not drop, malformed JSON and bad JSON paths, a
bad `PRAGMA vector_recall` value, an invalid `--requests` line, writes to
a view), `no_such_table`, `no_such_column`,
`no_such_function`, `no_such_index`, `no_such_method`, `no_such_model`,
`model_changed`, `ambiguous_column`, `wrong_argument_count` (also
parameters without values),
`misuse_of_aggregate` (also a window function without `OVER`),
`too_complex`, `table_exists`, `index_exists`, `not_null_violation`,
`unique_violation`, `primary_key_violation` (also a rowid or `INTEGER
PRIMARY KEY` that is not an integer), `check_violation`,
`generated_column`, `transaction_error` (also an unknown savepoint),
`no_such_branch`,
`branch_exists`, `vector_dimension_mismatch`, `database_busy`,
`write_conflict` (see "Several programs on one file"), `not_authorized`,
`too_many_connections` (see "Server"), `internal_error` (also a
database file that cannot be opened or written, and a `read_vectors()`
file that cannot be read). `too_complex` covers
expressions taller than 1000 levels (as SQLite: nesting and operator
chains both count, `1+1+…+1` with 1001 terms fails; a subquery counts as
tall as its tallest expression), queries nested more than 200 deep in
the text or 400 deep while running (CTEs reading CTEs), fts5 queries
with more than 500 nested brackets (long `OR`/`AND`/`NOT` chains in a
`MATCH` query are fine), recursive CTEs past their row limit, a text or blob past 256 MiB (`||`, `replace`, `hex`, `quote`,
`group_concat`; SQLite's limit is 1e9 bytes), a statement whose working
memory (sort buffers, temporary tables, intermediate values) passes 1.5
GB, and a statement whose output would pass 512 MB (each output line is
built in memory first; add a `LIMIT`).

## Coming from SQLite

The dump of an SQLite database is a script that minidb runs:
`sqlite3 old.db .dump | ./minidb new.db`, or in Python
`"\n".join(sqlite3.connect("old.db").iterdump())`. Tables, indexes, views,
triggers, `AUTOINCREMENT` counters, `user_version` (which a dump does not have:
set it) and fts5 tables arrive as they were: of those the dump has the inner
tables (`t_content`, `t_data` …), from which the rows are taken; the index is
made anew. Not taken over: a contentless fts5 table (`content = ''`: its text is
not in the dump), virtual tables of other modules (fts4, rtree, vec0 …), fts5
tables with a tokenizer that minidb does not have. The error says so, and their
inner tables are kept as ordinary ones, so that `INSERT INTO t(rowid, …) SELECT *
FROM t_content` can fill a table of your own.

## Planned (not done yet)

`fts5vocab`; virtual tables of other modules.
