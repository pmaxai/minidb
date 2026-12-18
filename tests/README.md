# Tests

Provided by the organizer. Do not change anything in this folder (SPEC hard rule 4).

```
python3 tests/run.py                         # all stages, fast build
python3 tests/run.py --quick                 # about a quarter of the files
python3 tests/run.py --check                 # against ./minidb-check
python3 tests/run.py tests/stage2 -v         # one folder, first failures in detail
python3 tests/run.py tests/stage2/order_by_01.test -v
```

The summary shows passed and total checks per stage. Details of every failure, and notes about crashes and memory errors, go to `/tmp/minidb-tests/last-run.log`. A machine-readable summary goes to `/tmp/minidb-tests/summary.json`. The exit code is 0 only if everything passed.

## How a test file runs

All statements of a file are sent to one `./minidb --json` process, separated by newlines, and the n-th output line is compared with the n-th statement. Directives such as `reopen` end that process and start a new one. If the program crashes, times out or reports a memory error, the affected checks fail.

## Test file format

Blocks are separated by blank lines. Lines starting with `#` are comments.

```
statement ok
CREATE TABLE t (a INTEGER, b TEXT);

statement ok changes=2
INSERT INTO t VALUES (1, 'x'), (2, NULL);

statement error
SELECT * FROM missing;

query sorted
SELECT a, b FROM t;
----
[1, "x"]
[2, null]
```

**`statement ok [changes=N]`**: the statement must succeed (and report `N` changed rows).

**`statement error [CODE] [@LINE:COLUMN] [hint~TEXT]`**: the statement must fail. From stage 9 on, tests also give the error code, the position and a text the hint must contain. The position is counted within the statement as written in the test file; the runner converts it to the position in the whole input.

**`query sorted|ordered [tol=X] [names=a,b] [recall=X] [cos=X avg=Y]`**: the query must succeed and return the rows after `----`, one JSON array per row, in the same encoding as the engine's output.

- `sorted`: rows are sorted on both sides before comparing (the query has no `ORDER BY`, or one that doesn't fix the order).
- `ordered`: the order must match.
- `tol=X`: reals may differ by a relative X (default 1e-9).
- `names=a,b`: the column names must match (always the last option; names may contain spaces).
- `recall=X`: only the first column (an id) is compared as a set, and the average share of expected ids found, over all such queries in the file, must be at least X.
- `cos=X avg=Y`: each row holds one vector; its cosine similarity with the expected vector must be at least X, and at least Y on average over the file.

Numbers compare by value (`2` equals `2.0`). Vectors compare element by element with a relative tolerance of 1e-5.

**Directives** (one line, as their own block):

- `database file`: the following statements use a new, empty database file instead of an in-memory database.
- `database memory`: back to an in-memory database.
- `reopen [branch=NAME]`: end the program and start it again on the same database file (on branch NAME).
- `size mark` and `size grow-at-most BYTES`: the database files may grow by at most BYTES since the mark.
- `describe`, followed by JSON lines: `./minidb --describe` must print an object that contains at least these keys and values.

In SQL, `{dir}` is replaced by the absolute path of the test file's folder (used for data files such as `read_vectors('{dir}/data/vec16.f32', 16)`).

## Crash tests (`.crash` files, stage 6)

A `.crash` file holds a small JSON configuration instead of SQL. The runner creates a database file, then repeats a round several times: it writes batches of rows (`autocommit`: one multi-row `INSERT` per batch; `transactions`: `BEGIN`, `INSERT`, an `UPDATE` of a counter, `COMMIT`), kills the program with `kill -9` at a random moment after some batches were confirmed, reopens the database and checks it. Every confirmed batch must be there in full, no batch may be there only in part, and the counter must match the number of batches. Each round is one check.

## Benchmarks

`python3 tests/bench.py` measures speed (SPEC "Speed"); `python3 tests/bench.py --list` shows the benchmarks. Its test data is generated once and kept in `/tmp/minidb-bench-data`; the first full run takes a little longer because of that.
