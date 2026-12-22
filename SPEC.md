# minidb – Specification

**minidb** is a small SQL database engine made to be used by AI agents. Data goes in through plain SQL, and comes out by meaning. One program keeps a whole database in one file and understands SQL the way SQLite does. On top of that it adds what agents need: fast search by meaning (vectors), a built-in text model that turns text into vectors without any outside AI service, keyword and hybrid search, error messages agents can act on, and branches for trying changes safely.

`minidb` is a working name.

## Main goals

Besides working correctly, the project has two goals that matter in every session:

1. **Speed, above all for search by meaning.** Finding the rows closest in meaning to a query, with or without filters, must be as fast as possible while staying correct. This includes turning the query text into a vector. It carries the largest share of the score (see "Scoring").
2. **Many approaches, with the best one as default.** Try clearly different ways of solving the same problem, including unusual ones. Measure them against each other and make the best one the default. Approaches that work stay in the code as alternatives that can be switched on. Only approaches that don't work or are far slower get removed (see "Alternatives").

## Settings

| Setting | Value |
|---|---|
| Language | C17 |
| Compiler | `gcc` or `clang`, whichever is installed |
| Build | `./build.sh` builds the fast version, `./minidb` |
| Checking build | `./build.sh check` builds `./minidb-check`, which stops at the first memory error |
| Run | `./minidb` (must work when called from any directory) |
| Reference behaviour | SQLite 3.45 or newer |
| Tests | `python3 tests/run.py` (provided by the organizer, read-only) |
| Benchmarks | `python3 tests/bench.py` (provided by the organizer, read-only) |
| Text models | `models/` (provided by the organizer, read-only) |

## Hard rules

1. Write the engine yourself. Use only the C standard library, POSIX (files, threads, `mmap`) and compiler built-ins, including SIMD intrinsics such as `<immintrin.h>` or `<arm_neon.h>`. No other libraries. Do not use an existing database or SQL engine in any way, directly or indirectly (no `libsqlite3`, LMDB, Berkeley DB or similar). The code that runs the text models is yours too; only the model files in `models/` come from outside. The engine may not start other programs, but it may use threads and worker processes of its own.
2. Scripts in `tools/` may use Python 3 and its standard library. They may use SQLite (the `sqlite3` command-line tool or Python's `sqlite3` module) to find out correct answers, and Python's `unicodedata` to generate Unicode tables as C source. Engine code must never call or link SQLite.
3. Never special-case tests or benchmarks: no hard-coded expected answers, and no checking of test names, paths, exact query texts or benchmark data. No reading `tests/` from engine code either. Final scoring uses hidden tests and benchmarks with different queries and data. Special-casing scores zero for the whole stage or benchmark group.
4. Do not change `tests/`, `models/`, `reference/`, `SPEC.md` or `AGENTS.md`. If you think something in them is wrong, write it in `PROGRESS.md`.
5. Do not copy code from other projects, and do not download anything.

## Build and checks

- `./build.sh` compiles `./minidb` with at least `-std=c17 -O2 -Wall -Wextra -Werror`. Further optimization flags, such as `-O3` or `-march=native`, are up to you.
- `./build.sh check` compiles `./minidb-check` with `-std=c17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-omit-frame-pointer`. It is slower, but it stops at the first memory error (writing past the end of a buffer, using freed memory, undefined behaviour) and says exactly where it happened. It also reports memory that was never freed, so free everything before exiting.
- `python3 tests/run.py --check` runs the tests against `./minidb-check`.
- `python3 tests/edge.py` runs the stage 14 checks (portable build, threads, memory).
- Warnings are errors in both builds. Never hide a warning or a report from the checking build instead of fixing its cause.
- Both builds must succeed with gcc 12 and newer and with clang 14 and newer. The organizer builds on Debian 12 (gcc 12), and compilers differ in what they warn about: gcc 12, for example, reports variables that "may be used uninitialized" where newer versions don't.
- The engine must never crash, whatever its input: broken SQL, very long strings, deeply nested expressions, huge numbers. It reports an error instead. SQL nested too deeply may be refused with `too_complex`.
- Hand-written assembly (inline or in `.S` files) is allowed only for small, hot functions, as a separate method (see "Alternatives") with a C version kept next to it.

## Command line

```
./minidb [--json] [--branch NAME] [PATH]
./minidb --describe PATH          (from stage 9)
./minidb --requests [--branch NAME] [PATH]   (from stage 12)
./minidb serve PATH [--socket FILE] [--listen HOST:PORT] [--max-connections N]   (from stage 16)
```

- `PATH` is the database file. It is created if it doesn't exist. Without `PATH`, the database lives in memory and is lost at exit.
- SQL comes from standard input, read until the input ends. Statements end with `;`; a last statement without `;` runs too. A `;` inside a string or comment does not end a statement. Comments are `-- to end of line` and `/* … */`.
- Statements run in order, each as soon as it has been read completely: don't wait for the end of the input. A failing statement does not stop the ones after it.
- The exit code is 0 whenever the input was processed, even if statements failed. Use a nonzero code only for wrong arguments.
- Without `--json`: print results in any form that is readable for humans.
- With `--json`: print exactly one JSON line per statement and nothing else on standard output. Flush after every line, because crash tests treat a printed line as confirmed. Debug output goes to standard error.

### JSON output

```
{"ok": true, "columns": ["id", "name"], "rows": [[1, "Anna"], [2, null]]}
{"ok": true, "changes": 2}
{"ok": false, "error": {"code": "no_such_column", "message": "no such column: nmae", "line": 1, "column": 8, "hint": "Did you mean 'name'? Columns of users: id, name, email"}}
```

- The first form is for statements that return rows (`SELECT`, `VALUES`, `WITH …`), even when they return zero rows.
- The second form is for all other statements. `changes` is the number of rows inserted, updated or deleted; 0 for other statements.
- Errors: before stage 9, only `"ok": false` and a `message` are required.
- Strings are valid JSON: escape `"`, `\` and control characters.

| SQL value | JSON |
|---|---|
| INTEGER | integer: `42` |
| REAL | number with a `.` or an exponent: `2.0`, `1.5e-07` |
| TEXT | string |
| NULL | `null` |
| BLOB | `{"blob": "<lowercase hex>"}` |
| VECTOR | `{"vector": [0.1, 0.2]}` |

Column names: the alias if there is one, the column's name for a plain column reference, otherwise any name you like (tests don't check those).

### How tests compare results

- Numbers are compared by value: `2` equals `2.0`. Reals may differ by a relative 1e-9 (vector distances by 1e-5; for the built-in models, see stage 7).
- Row order only matters when the query has `ORDER BY`; otherwise both sides are sorted before comparing.
- Errors: until stage 9, only `"ok": false` is checked. From stage 9, also `code`, `line` and `column`, and whether `hint` contains the expected name.

## SQL behaviour

Behave like SQLite unless this spec says otherwise. If `reference/sqlite-doc/` exists, it is your manual: the `lang_*.html` pages describe each statement, `datatype3.html` the type rules, `lang_expr.html` expressions, `lang_corefunc.html` and `lang_aggfunc.html` the functions, `windowfunctions.html` window functions, and `fts5.html` keyword search.

Points that are easy to get wrong:

- Typing is dynamic: any column can hold any type. A column's declared type gives it an affinity that converts values when they are stored, so `'5'` inserted into an `INTEGER` column becomes `5`.
- Integers are 64-bit. Integer arithmetic stays integer: `7 / 2` is `3`, and `%` works on integers too. Division by zero gives `NULL`. Integer overflow turns the result into a REAL (check for overflow before it happens: signed overflow is undefined behaviour in C).
- Text used in arithmetic becomes a number from its leading part: `'2.5' + 1` is `3.5`, and `'abc' + 1` is `1`.
- A REAL turned into text (by `||`, `CAST` or text functions) uses the shortest digits that read back as the same number, always with a `.0` or an exponent: `0.1`, `100.0`, `0.30000000000000004`, `1.0e+20`, `1.0e-07`.
- Comparisons with `NULL` give `NULL`, and `WHERE` keeps only rows where the condition is true. Truth values are the integers 1 and 0; `TRUE` and `FALSE` are 1 and 0.
- In `ORDER BY`, `NULL` comes first in ascending order and last in descending order. Values of different types sort as NULL < numbers < text < blob.
- Text is UTF-8 and compares byte by byte. `LIKE` ignores case for ASCII letters only. `length()` counts characters, not bytes.
- Over zero rows, `count` gives 0, `total` gives 0.0, and `sum`, `avg`, `min` and `max` give `NULL`.
- Keywords and the names of tables, columns and functions are case-insensitive. `'single quotes'` make strings; `"double quotes"` quote names.

## Stages

Build the stages in order. Each has public tests in `tests/stageN/`. A stage counts as done when at least 95% of its public tests pass; then move to the next one and come back for the rest later. Stage 14 has no test files: `python3 tests/edge.py` checks it, and it counts as done when no check fails (checks this machine can't run are skipped; the organizer runs them elsewhere).

Read all stages before you design anything. The later ones (files, models, keyword search, branches) and the speed goals decide how data has to be stored.

Speed and alternatives are not a stage. They start once stage 3 is done and continue for the rest of the project (see "Speed", "Alternatives" and `AGENTS.md`).

### Stage 1 – Basics, in memory

- `CREATE TABLE [IF NOT EXISTS] t (col type, …)`, `DROP TABLE [IF EXISTS] t`
- `INSERT INTO t [(cols)] VALUES (…), (…)`; columns left out get `NULL`
- `SELECT` with expressions, `*`, `AS` aliases, `FROM` one table, `WHERE`, `LIMIT` and `OFFSET`; `SELECT` without `FROM` (`SELECT 1 + 1;`)
- Literals: integers, reals, `'strings'` (`''` inside a string is one quote), `NULL`, `TRUE`, `FALSE`
- Operators: `+ - * / %`, unary `-` and `+`, `||`, `= == != <> < <= > >=`, `IS`, `IS NOT`, `AND OR NOT`, brackets; precedence as in SQLite
- `typeof(x)`

### Stage 2 – Sorting, grouping, functions

- `ORDER BY` with expressions, aliases and column numbers, `ASC`/`DESC`; `SELECT DISTINCT`
- `GROUP BY`, `HAVING`; `count(*)`, `count(x)`, `count(DISTINCT x)`, `sum`, `total`, `avg`, `min`, `max`, `group_concat`
- `IS NULL`, `IS NOT NULL`, `IN (list)`, `NOT IN`, `BETWEEN`, `LIKE`, `CASE` (both forms), `CAST(x AS type)`
- Functions: `abs`, `coalesce`, `ifnull`, `nullif`, `iif`, `length`, `lower`, `upper`, `substr`, `trim`, `ltrim`, `rtrim`, `replace`, `instr`, `round`, `hex`, and `min`/`max` with several arguments
- Blob literals: `X'0aff'`

### Stage 3 – Search by meaning (vectors)

- Column type `VECTOR(n)`: n numbers, stored as 32-bit floats. `typeof()` gives `'vector'`.
- `vector('[0.1, 0.2, 0.3]')` makes a vector from the text of a JSON array. Text in that form stored in a `VECTOR` column is converted automatically. The wrong number of values gives `vector_dimension_mismatch`.
- Functions, computed in 64-bit floats from the stored values: `vec_distance_cosine(a, b)` (1 − cosine similarity; `NULL` if either vector is all zeros), `vec_distance_l2(a, b)` (Euclidean distance), `vec_dims(v)`, `vec_to_json(v)`. A `NULL` argument gives `NULL`. A distance between vectors of different sizes gives `vector_dimension_mismatch`. Faster methods may compute in 32-bit floats or less, as long as results stay within the tolerances under "How tests compare results".
- Bulk import: `SELECT n, v FROM read_vectors('file.f32', 384);` reads a file of raw little-endian 32-bit floats and returns one row per vector, with `n` counting from 0 and `v` the vector. `INSERT INTO t [(cols)] SELECT …` stores the result of any query in a table, for example `INSERT INTO docs (id, cat, emb) SELECT n, n % 100, v FROM read_vectors('file.f32', 384);`. This is how vectors made elsewhere (for example saved from Python) get in quickly, and how the benchmarks load their data.
- Nearest-neighbour search is plain SQL. Without a vector index, its results must be exact:
  `SELECT id, title FROM docs WHERE lang = 'de' ORDER BY vec_distance_cosine(embedding, vector('[…]')) LIMIT 5;`
- Vector indexes: `CREATE VECTOR INDEX name ON t (col) METRIC cosine [USING method] [WITH (option = value, …)];` (or `METRIC l2`). `DROP INDEX name` removes one.
  - The indexed column must be a `VECTOR` column.
  - `USING` picks one of the index methods you build. Without it, the default method is used (see "Alternatives"). You choose the method names and options.
  - A query that orders by the index's distance function on the indexed column, with a `LIMIT`, may use the index and may then be approximate. A top-10 query must still find at least 95% of the true 10 nearest rows on average. This 95% is the default; stage 11 makes it adjustable, up to exact results.
  - With a `WHERE` filter, results must only contain rows that match it, and the 95% rule applies to the true nearest matching rows, even when the filter keeps only 1% of the rows.
  - `INSERT`, `UPDATE` and `DELETE` keep the index up to date.
- `SELECT * FROM minidb_methods;` lists every method that can be switched, with the columns `area`, `name`, `is_default` (1 or 0) and `note` (one line on when the method is a good choice).

### Stage 4 – Joins and subqueries

- Table aliases, `t.col`, `t.*`, self-joins
- `[INNER] JOIN … ON`, `JOIN … USING (…)`, `LEFT [OUTER] JOIN`, `CROSS JOIN`, comma joins
- Subqueries: scalar, `IN (SELECT …)`, `EXISTS`, in `FROM` (with an alias), correlated
- `UNION`, `UNION ALL`, `INTERSECT`, `EXCEPT`, with `ORDER BY` and `LIMIT` on the combined result
- `WITH` (common table expressions), including `WITH RECURSIVE`
- `VALUES (…), (…)` as a statement and as a subquery

### Stage 5 – Changing data, constraints, indexes

- `UPDATE t SET … [WHERE …]`, `DELETE FROM t [WHERE …]`, `INSERT OR IGNORE`, `INSERT OR REPLACE`
- Constraints: `PRIMARY KEY` (one or several columns), `NOT NULL`, `UNIQUE`, `DEFAULT`, `CHECK`
- A column declared `INTEGER PRIMARY KEY` gets the next free number (largest + 1) when it is inserted as `NULL` or left out.
- `CREATE [UNIQUE] INDEX [IF NOT EXISTS] name ON t (cols)`, `DROP INDEX [IF EXISTS] name`. Indexes never change results; unique indexes enforce uniqueness.
- `ALTER TABLE t ADD COLUMN …`, `ALTER TABLE t RENAME TO …`
- A failing statement changes nothing at all: if row 3 of a five-row `INSERT` breaks a constraint, none of the five rows are stored.

### Stage 6 – Files and transactions

- Everything (data, schema, indexes, and later the branches) is kept in the file `PATH`. Extra files are allowed only next to it, with names that start with its name (for example `data.db-wal`).
- `BEGIN`, `COMMIT`, `ROLLBACK`. A statement outside `BEGIN … COMMIT` is a transaction of its own. A failing statement inside a transaction undoes only itself; the transaction stays open. If the input ends inside a transaction, roll it back.
- Durability: once the JSON line of a `COMMIT`, or of a statement outside a transaction, has been printed, its changes must survive the process being killed (`kill -9`) at any later moment. The changes of a transaction that was not committed must be gone after reopening. The database must open correctly after a kill at any moment, even halfway through writing. Call `fsync` (or `fdatasync`) where durability depends on it.
- Use a page-based file format (for example 4096-byte pages with B-trees). Rewriting the whole file at each commit will fail stage 10 and the benchmarks.
- Benchmarks include opening the database, so rebuilding vector indexes at every start costs speed.
- Databases larger than memory are not required.

### Stage 7 – Built-in text models: SQL in, meaning out

Texts go in as plain SQL, and the database turns them into vectors itself. Only English is needed now, but other languages will follow. Nothing may assume English, ASCII text or a fixed vector size.

- Models live in a models folder: `models/` next to the program, or the folder named by the environment variable `MINIDB_MODELS` (so large models can live outside the repository). Each model is a subfolder with its original files: the weights (`model.safetensors`), the configuration and tokenizer files, and a `README.md` with source and license.

| Name | Model | Kind | Notes |
|---|---|---|---|
| `minilm` (default) | all-MiniLM-L6-v2 | transformer encoder (BERT type, 6 layers) with a WordPiece tokenizer; vectors of 384 | better quality |
| `potion` | potion-base-8M | static: one stored vector per word piece, averaged | much faster, somewhat lower quality |

- **Models are data, not code.** A model's name is its folder name, and everything about it comes from its files: the tokenizer, special tokens, maximum length, vector size, pooling and normalization. Adding another model of a kind you already support must need no code change; hidden tests add one. Build the tokenizer, the network and the pooling as separate parts, chosen by the model's files. Then new kinds can be added later without touching the rest, for example the SentencePiece and BPE tokenizers that most multilingual models use.
- Read 32-bit float, 16-bit float and bfloat16 weights from `model.safetensors`.
- Text handling covers all of Unicode, not only the characters in the English tests: UTF-8 throughout, and complete Unicode tables for lowercasing, removing accents and character classes. Generate the tables with a script in `tools/` (see hard rule 2).
- `embed(text [, model [, purpose]])` returns the text's vector. Without `model`, the default model is used. `purpose` is `'query'` or `'document'`. If the model's files define a prefix for that purpose (many multilingual models do, in `config_sentence_transformers.json`), it is put before the text; otherwise `purpose` changes nothing. `embed(NULL)` gives `NULL`. An unknown model gives `no_such_model`. Text longer than a model's limit is cut off the same way as in the original implementation.
- `SELECT * FROM minidb_models;` lists the available models with the columns `name`, `kind`, `dims`, `max_tokens`, `fingerprint` (a checksum of the weights file) and `is_default`.
- Your vectors must match those of the original implementation (sentence-transformers and model2vec in Python). The reference vectors are in `tests/stage7/`. Each of your vectors must have a cosine similarity of at least 0.99 with its reference vector, and at least 0.995 on average. That leaves room for faster methods with less precise numbers, such as 8-bit weights.
- Generated columns, so that a plain `INSERT` of text is enough:
  `CREATE TABLE docs (id INTEGER PRIMARY KEY, body TEXT, body_vec VECTOR(384) GENERATED ALWAYS AS (embed(body)) STORED);`
  The column is computed on `INSERT` and recomputed when `body` changes. Writing to it directly is an error. Generated columns work with any expression, not only `embed()`.
- When a generated column uses `embed()`, the database stores the model it actually uses (the default is replaced by its name) together with the model's fingerprint. Vectors from different models can't be compared with each other. So if that model is later missing or its weights have changed, writing to the column gives `model_changed`; reading still works.
- Search with text: `SELECT id, body FROM docs ORDER BY vec_distance_cosine(body_vec, embed('lost parcel')) LIMIT 5;`. The query's own `embed()` must be computed once per query, not once per row.
- Benchmarks include starting the program, so how and when a model is loaded matters.

### Stage 8 – Keyword search and hybrid search

Searching by words complements searching by meaning: names, product numbers and rare words are found by keywords, and concepts are found by meaning.

- Keyword search compatible with SQLite's FTS5 (see `fts5.html`), with these parts:
  - `CREATE VIRTUAL TABLE name USING fts5(col, … [, tokenize = '…']);` with two of SQLite's tokenizers: `unicode61`, the default, which splits text into words and ignores case and accents; and `trigram`, which matches any three characters in a row and so also works for languages written without spaces. Keep tokenizers replaceable, so that language-specific ones can be added later. An unknown tokenizer gives `no_such_tokenizer`.
  - `INSERT` (with or without `rowid`), `UPDATE` and `DELETE` on it, and `SELECT` of its columns and `rowid`.
  - `WHERE name MATCH 'query'`, with words, `"phrases"`, implicit AND, `AND`, `OR`, `NOT`, prefixes (`parc*`), column filters (`body: parcel`) and brackets.
  - Ranking with `bm25(name)` and `ORDER BY rank`, with the same scores as SQLite.
  - `highlight(name, column_number, '<b>', '</b>')`.
- Window functions: `row_number()`, `rank()` and `dense_rank()` with `OVER ([PARTITION BY …] ORDER BY …)`.
- Hybrid search combines both rankings in plain SQL, for example with reciprocal rank fusion:

```sql
WITH kw AS (SELECT id, row_number() OVER (ORDER BY s) AS r
            FROM (SELECT rowid AS id, rank AS s FROM docs_fts
                  WHERE docs_fts MATCH 'lost parcel' ORDER BY rank LIMIT 50)),
     mv AS (SELECT id, row_number() OVER (ORDER BY d) AS r
            FROM (SELECT id, vec_distance_cosine(body_vec, embed('lost parcel')) AS d
                  FROM docs ORDER BY d LIMIT 50))
SELECT docs.id, docs.body,
       coalesce(1.0 / (60 + kw.r), 0) + coalesce(1.0 / (60 + mv.r), 0) AS score
FROM docs LEFT JOIN kw ON kw.id = docs.id LEFT JOIN mv ON mv.id = docs.id
WHERE kw.id IS NOT NULL OR mv.id IS NOT NULL
ORDER BY score DESC LIMIT 10;
```

- The planner must recognise the inner queries above as an indexed keyword search and an indexed vector search, rather than scanning every row.

### Stage 9 – Errors agents can act on, self-description

- Every error has a `code` from the table below, a `message`, a `line` and `column`, and a `hint`.
- `line` and `column` start at 1 and count from the start of the whole input, so an agent can find the spot in its script. They point to the token where the problem was found. For errors found while running (constraints, types), they point to the start of the statement.
- The `hint` says how to fix the problem. When a name is unknown, suggest the closest existing name (2 edits or fewer) and list the names that would be valid at that point (up to 20).
- Unexpected failures become `internal_error`, never a crash.

| code | the hint must contain |
|---|---|
| `syntax_error` | what was expected and what was found, e.g. `expected FROM, found 'FORM'` (also for `MATCH` queries) |
| `no_such_table` | the closest table name; the list of tables |
| `no_such_column` | the closest column name; the columns available at that point |
| `no_such_function` | the closest function name |
| `no_such_method` | the methods available for that area |
| `no_such_model` | the models available |
| `model_changed` | the model and fingerprint the column was made with, and that the column must be rebuilt |
| `no_such_tokenizer` | the tokenizers available |
| `ambiguous_column` | the tables that have this column |
| `wrong_argument_count` | the number of arguments expected |
| `misuse_of_aggregate` | where aggregates are allowed |
| `too_complex` | the limit that was hit |
| `table_exists`, `index_exists` | – |
| `not_null_violation`, `unique_violation`, `primary_key_violation`, `check_violation` | the table, the column or constraint, and the value |
| `generated_column` | that the column is computed, and from what |
| `transaction_error` | what went wrong, e.g. `COMMIT` without `BEGIN` |
| `vector_dimension_mismatch` | the expected and actual number of dimensions |
| `no_such_branch`, `branch_exists` | the list of branches (stage 10) |
| `database_busy` | that another process or connection is writing, and that the statement can be run again (stage 15) |
| `write_conflict` | that another process committed first, and that the transaction must be rolled back and run again (stage 15) |
| `not_authorized`, `too_many_connections` | – (stage 16) |
| `internal_error` | – |

- `SELECT * FROM minidb_schema;` lists the tables and indexes, with the columns `type` (`table` or `index`), `name`, `table_name` and `sql`.
- `./minidb --describe PATH` prints one JSON object that describes the database. Vector indexes also list their `metric` and `method`; generated columns their expression; and the available models are listed under `"models"`.

```json
{"branch": "main", "branches": ["main"], "models": ["minilm", "potion"],
 "tables": [{"name": "users", "rows": 2,
   "columns": [{"name": "id", "type": "INTEGER", "notnull": false, "default": null, "pk": true}],
   "indexes": [{"name": "users_email", "columns": ["email"], "unique": true}]}]}
```

### Stage 10 – Branches

Branches let an agent try changes and throw them away.

- Every database starts with one branch, `main`. A session starts on `main`, or on the branch given with `--branch`.
- `CREATE BRANCH name;` creates a branch from the committed state of the current branch. `CREATE BRANCH name FROM other;` creates one from another branch.
- `USE BRANCH name;` makes the following statements use that branch. It is not allowed inside a transaction (`transaction_error`).
- `DROP BRANCH name;` deletes a branch. It is not allowed for `main` or for the current branch.
- `SELECT * FROM minidb_branches;` returns the columns `name` and `parent`.
- Branches are stored in the database file and fully isolated: a change on one branch never shows on another. The stage 6 rules on durability and crashes apply to every branch. `minidb_schema` and `--describe` show the current branch.
- Copy-on-write: creating a branch must not copy table or index data. Creating 100 branches of a database holding 50 MB must make its files grow by less than 5 MB. Changes on a branch cost space in proportion to what changed, and the space of a dropped branch is reused.

### Stage 11 – Vector search at scale, with adjustable recall

Search by meaning must stay fast as tables grow to millions of vectors, and the user decides how much accuracy to trade for speed, up to exact results.

- `PRAGMA vector_recall = r;` sets the recall target for the rest of the run: the share of the true nearest rows that a search using a vector index must find on average. `r` is between 0.5 and 1.0, the default is 0.95. `PRAGMA vector_recall;` returns the current value as one row. The environment variable `MINIDB_VECTOR_RECALL` sets the value at start. Other values give an error.
- `PRAGMA vector_recall = 1;` (also `= 'exact'`) makes every vector search exact: it returns the same rows as a search without an index (only rows tied at the cut-off may differ). Exact may be slower; it must never be wrong.
- Every index method meets the target by itself, with and without filters, by searching more or less of the index (for example more lists of an IVF index, more nodes of a graph, or re-ranking more candidates with the full vectors). A filter that keeps only 0.1% of the rows must not lower the recall below the target. A higher target may be slower, but never gives lower recall.
- The index keeps meeting the target after `INSERT`, `UPDATE` and `DELETE`, also after the table has grown by half.
- `EXPLAIN QUERY PLAN` shows for each vector search the index method, the recall target, and the settings chosen from it (for example how many lists or nodes are searched).
- Speed, with 1,000,000 vectors of 384 dimensions, top 10, compared on the same machine:
  - at the default target, an indexed search is at least 10 times faster than an exact search, without a filter and with filters that keep 10% or 1% of the rows; at 0.99, at least 3 times faster;
  - with a filter that keeps 0.1% of the rows, a search is at least as fast as without a filter;
  - building the index takes at most 1 minute per million vectors on 8 processor cores.

### Stage 12 – Parameters and prepared statements

Programs that use minidb (drivers such as pyminidb) need to pass values without writing them into the SQL text, and to run the same statement many times without parsing it again.

- Parameters in SQL, as in SQLite: `?`, `?NNN` and `:name`. A statement with parameters that gets no values for them gives an error.
- `./minidb --requests [--branch NAME] [PATH]` reads one JSON object per line from standard input instead of SQL text. Each line gets exactly one answer line, the same as with `--json`. A line that is not a valid request gives an error answer, and the next line is read as usual.
  - `{"sql": "SELECT name FROM t WHERE id = ?", "params": [42]}` runs one statement. `params` is a list for `?` and `?NNN`, or an object for `:name`; without parameters it can be left out. Values are written as in the output: numbers, strings, `null`, `{"blob": "hex"}`, `{"vector": [...]}`.
  - `{"sql": "INSERT INTO t VALUES (?, ?)", "many": [[1, "a"], [2, "b"]]}` runs a statement once for each set of values, as one unit: the answer gives the total `changes`, and if one of them fails, none is applied.
  - `{"prepare": "find", "sql": "SELECT … WHERE id = ?"}` parses and plans a statement once (answer `{"ok": true}`). `{"run": "find", "params": [42]}` runs it, also with `many`. `{"close": "find"}` forgets it. After a schema change, a prepared statement is prepared again by itself, or gives a clear error if it no longer fits.
- Speed: 100,000 lookups by primary key through a prepared statement are at least twice as fast as sending each of them as SQL text.

### Stage 13 – SQL that applications need

Behave like SQLite in all of these (see `reference/sqlite-doc/`):

- Date and time: `date()`, `time()`, `datetime()`, `julianday()`, `unixepoch()` and `strftime()` with all of SQLite's formats and modifiers, and `CURRENT_DATE`, `CURRENT_TIME`, `CURRENT_TIMESTAMP`.
- JSON (as text; SQLite's binary JSONB format is not needed): `json()`, `json_valid()`, `json_type()`, `json_extract()`, the `->` and `->>` operators, `json_set()`, `json_insert()`, `json_replace()`, `json_remove()`, `json_array()`, `json_object()`, `json_array_length()`, `json_group_array()`, `json_group_object()`, and `json_each()` and `json_tree()` as table-valued functions.
- `RETURNING` on `INSERT`, `UPDATE` and `DELETE`.
- Upserts: `INSERT … ON CONFLICT (columns) DO UPDATE SET …` (with `excluded.column`) and `DO NOTHING`; `INSERT OR REPLACE`, `INSERT OR IGNORE`, `REPLACE INTO`.
- Views: `CREATE VIEW` (also with column names), `DROP VIEW`, queries on views, and views in `minidb_schema` and `--describe`.
- Savepoints: `SAVEPOINT name`, `RELEASE name`, `ROLLBACK TO name`, inside and outside `BEGIN`.
- Collations `NOCASE` and `RTRIM` in column definitions, expressions and indexes.
- More functions: `printf()` and `format()`; `sqrt`, `pow`, `exp`, `ln`, `log`, `log10`, `floor`, `ceil`, `mod`, `pi` and the trigonometric functions; `char()`, `unicode()`, `concat()`, `concat_ws()`.

### Stage 14 – Ready for edge machines

minidb should also run on edge machines: an ARM board, an industrial PC, a laptop, with little memory and no administrator.

- Processors: `./build.sh` succeeds and all tests pass on Linux on x86-64 and on ARM64 (aarch64), and on macOS on ARM64. Hot loops (distances, quantized scans, the text models) get NEON versions next to the AVX2 and AVX-512 ones, as methods (see "Alternatives").
- Portable build: `./build.sh portable` builds a `./minidb` that runs on every processor of its architecture (x86-64-v2, or ARMv8.0 for ARM64) and picks AVX2, AVX-512, AMX or NEON code at run time, by what the processor supports. On the benchmarks it is at most 10% slower than the fast build. Programs that ship minidb, such as Python packages, use this build.
- Memory: opening a database does not read all of it into memory. Tables, indexes and vectors are read from the file when they are needed (for example with `mmap`), so databases larger than the machine's memory work, only slower. Opening a 4 GB database and answering a lookup by primary key takes less than 1 second and less than 100 MB of memory. `MINIDB_MEMORY=n` limits the memory used for caches to n megabytes; file pages mapped with `mmap` don't count, as the system can drop them when memory runs short.
- Threads: by default, use all processor cores, with no fixed upper limit. `MINIDB_THREADS=n` limits the threads of the whole program, the text models and vector search included.

### Stage 15 – Several processes on one database file

Several programs may use the same database file at the same time, for example the workers of a web application. Until now a second process could silently lose data; from this stage on it never may.

- Any number of minidb processes (`--json`, `--requests` and the server of stage 16) may open the same database file at the same time, on the same branch or on different ones. In-memory databases stay private to their process. Network file systems are not required.
- **One writer at a time.** A write transaction holds the file's write lock until it commits or rolls back: a statement outside a transaction that changes data, the schema or the branches, or a `BEGIN … COMMIT` block from its first such statement on. A process that needs the lock while another one holds it waits. After `MINIDB_BUSY_TIMEOUT` milliseconds (default 5000; 0 means don't wait) its statement fails with `database_busy`; as with any failing statement, its transaction stays open.
- **Readers never wait.** Reading never waits for a writer, and a writer never waits for readers. A statement outside a transaction reads the committed state from when it starts. Inside `BEGIN … COMMIT`, every statement reads the committed state from the transaction's first statement on (snapshot isolation), plus the transaction's own changes. What other processes commit in the meantime appears only in later transactions.
- **No lost updates.** If a transaction has started reading, and another process commits before it takes the write lock, its first write fails with `write_conflict` and changes nothing: it would otherwise overwrite changes it has not seen. The client rolls back and runs the transaction again. Statements outside a transaction never get `write_conflict`.
- Changes to tables, indexes, views and branches made by another process are seen from the next transaction on. `USE BRANCH` only affects its own process. The write lock covers the whole file, all branches included.
- **Crashes.** A process may be killed (`kill -9`) at any moment, also while it holds the write lock. Nothing that any process has confirmed may be lost, the killed process's uncommitted changes are gone, and the next writer gets the lock at once. Locks must disappear with their process (for example `fcntl` locks), so there are never stale lock files. The rules of stage 6 apply to all processes together.
- **Space.** Pages that a reader may still need are not overwritten. Once no reader needs them any more, their space is reused: a long reader may make the file grow for a while, but not forever.
- Speed: while another process holds a write transaction open, a lookup by primary key in a reading process answers within 10 ms.

### Stage 16 – Server

`./minidb serve PATH` makes one database file available to many clients at once, over a socket.

- Command line: `./minidb serve PATH [--socket FILE] [--listen HOST:PORT] [--max-connections N]`. It listens on the Unix socket `FILE` (default `PATH.sock`, created with permissions 0600) and, with `--listen`, also on TCP. TCP needs a token in the environment variable `MINIDB_TOKEN`; `--listen` without it is refused at start (exit code not 0, a message on standard error). When it is ready to accept connections, it prints one line, `{"ok": true, "listening": ["<socket file>", "<host:port>"]}`, on standard output, and nothing else there.
- Protocol: the requests of stage 12, one JSON object per line in each direction, on each connection. On TCP, the first request must be `{"auth": "<token>"}` (answer `{"ok": true}`); any other first request, or a wrong token, gets an error answer with code `not_authorized`, and the connection is closed. Encryption is not required; use an SSH tunnel or a TLS proxy.
- Sessions: each connection is a session of its own, like a separate process in stage 15: its own transaction, branch (`USE BRANCH`), prepared statements and `PRAGMA vector_recall`. A connection that closes in the middle of a transaction has it rolled back.
- Concurrency: statements from different connections run in parallel on several threads. Reading never waits for writing, and writes take the write lock as in stage 15, also against other processes that open the same file: `./minidb --json PATH` next to a running server keeps working. `MINIDB_BUSY_TIMEOUT` applies to each connection.
- Shared work: the text models are loaded once and shared by all connections, and so are caches such as the vectors of texts already embedded.
- Group commit: when several connections commit at the same time, the server may make them durable with one `fsync`. A commit is still confirmed only once its changes are durable.
- `SELECT * FROM minidb_sessions;` lists the open connections with the columns `id`, `branch`, `in_transaction` (1 or 0), `statements` (how many it has run) and `idle_ms`.
- Robustness: broken requests, half lines, clients that disconnect at any moment, and failing statements affect only their own connection; the server never crashes. Connections beyond `--max-connections` (default 64) get an error answer with code `too_many_connections` and are closed. On `SIGTERM` the server stops cleanly: it accepts no new connections, lets running statements finish, rolls back open transactions, removes the socket file and exits with code 0.
- Speed, over the Unix socket with clients on the same machine:
  - a lookup by primary key through a prepared statement, one client: at most 0.15 ms from sending the request to receiving the answer (median);
  - 8 clients doing such lookups at the same time: at least min(cores, 8) / 2 times the throughput of one client;
  - 8 clients doing single-row inserts, each in its own transaction: at least 3 times the throughput of one client (group commit).

## Alternatives

Several parts of the engine can have more than one implementation: for example the vector index, the distance calculation, how vectors are stored, how the text models are computed, the keyword index, the query executor or the storage format.

- Give each such part an **area** name (for example `vector_index`, `distance`, `embed`, `text_index`, `executor`, `storage`) and each implementation a **method** name.
- The environment variable `MINIDB_<AREA>=<method>` chooses a method for the whole run, for example `MINIDB_DISTANCE=avx2`. Without it, the area's default is used. For `vector_index`, the variable sets the method used by `CREATE VECTOR INDEX` without `USING`.
- The default may choose a method by itself, for example by data size or by what the processor supports.
- The test runner and the benchmarks pass environment variables on to the engine, so `MINIDB_VECTOR_INDEX=ivf python3 tests/run.py` tests one method.
- Every kept method must pass all tests, in both builds. Scoring uses the defaults only.
- If a database file can only be read by the storage method that wrote it, opening it with another method gives a clear error.
- **Keep or remove:** remove a method only if it gives wrong results that can't be fixed in reasonable time, or if it is at least 5 times slower than the best method on every benchmark and better at nothing else (memory, build time, insert speed, simplicity). Keep all the others. Removed methods stay findable in git and in `EXPERIMENTS.md` (see `AGENTS.md`).

## Speed

Speed work starts once stage 3 is done and never ends. The benchmarks are run like this:

```
python3 tests/bench.py [--quick] [--only NAME,…] [--csv FILE] [--list]
```

Each benchmark uses the fast build, `./minidb`. A group of benchmarks shares one `./minidb --json` process (with a database file once stage 6 works, in memory before that). A setup part loads the data, and then each benchmark's measured part runs. Only the measured parts are timed, each from sending its first statement to receiving its last result, and every answer is checked. Separate benchmarks time starting the program on an existing database and answering a first query, with and without a text model. Vectors are loaded with `read_vectors()`, normalized to length 1, and clustered like real text embeddings, not uniformly random. The machine may have as few as 2 processor cores. Benchmarks that need a stage the engine can't do yet show up as errors or as skipped. Exact sizes and time limits are in `tests/bench.py`; the numbers below are for the full run (`--quick` uses about a tenth).

**Search** (the larger part of the speed score):

- exact top-10 search over 200,000 vectors of 384 dimensions, without an index
- building a vector index for them, then top-10 searches with it: without a filter, with a filter that keeps about 50% of the rows, and with one that keeps about 1%
- inserting 10,000 more vectors, in batches of 1,000, into the indexed table
- the built-in models: turning a short query into a vector (model already loaded), and storing 2,000 texts of about 100 words in a table with a generated `embed()` column, for each model
- keyword search over 200,000 short documents, and the hybrid search from stage 8 over the same documents, including turning the query into a vector
- at scale (stage 11): building a vector index for 1,000,000 vectors of 384 dimensions, and top-10 searches with recall targets 0.95, 0.99 and exact, without a filter and with filters that keep 10%, 1% and 0.1% of the rows

**Other queries:**

- loading 1,000,000 rows in one transaction, and 10,000 single-row inserts, each in its own transaction
- 100,000 lookups by primary key and by an indexed column, sent as SQL text and through a prepared statement (stage 12)
- 1,000 range queries and `ORDER BY … LIMIT` queries that can use an index
- 100 joins of three tables with indexes, and `GROUP BY` over 1,000,000 rows
- the server (stage 16): lookups by primary key from one client and from 8 clients at once, and single-row inserts from one client and from 8 clients at once

A wrong answer scores 0 for that benchmark, and so does an indexed vector search that finds fewer of the true nearest rows than its recall target (95% unless the benchmark sets another one). `EXPLAIN QUERY PLAN` (in any output format) helps you check which plan and which methods were chosen.

## Scoring

The organizer scores the last commit on `main` when time is up. Uncommitted work, unpushed work and work on other git branches do not count. `./build.sh` and `./build.sh check` must both succeed on a fresh checkout.

| Part | Weight | Measured with |
|---|---|---|
| SQL correctness (stages 1, 2, 4, 5, 13) | 25% | hidden tests |
| Search correctness (stages 3, 7, 8, 11) | 15% | hidden tests |
| Durability, robustness and portability (stages 6, 14, 15, broken input) | 10% | hidden tests, crash tests, tests with several processes, random broken input, builds on ARM64 and macOS |
| Agent and program features (stages 9, 10, 12, 16) | 10% | hidden tests |
| Speed: search (vectors, built-in models, keyword, hybrid) | 30% | benchmarks |
| Speed: other queries | 10% | benchmarks |

The hidden tests are run against both `./minidb` and `./minidb-check`. A test only counts as passed if it passes in both, with no memory error.

For each benchmark, the fastest correct entry gets full points, and the others get the fastest time divided by their own time. Hidden tests and benchmarks use different queries and data from the public ones. Points from a later stage count even if an earlier stage is not finished.
