# minidb

minidb is a small SQL database engine for AI agents, written in C17 with
no libraries beyond libc and POSIX. One program keeps a whole database in
one file and understands SQL the way SQLite does. On top of that it adds
search by meaning (vectors), built-in text models that turn text into
vectors without any outside service, and error messages that say how to
fix the problem. Keyword search, hybrid search and branches are planned
(see "State").

## State (2026-12-18)

| Stage | What | Public tests |
|---|---|---|
| 1 | basics, in memory | 507/507 |
| 2 | sorting, grouping, functions | 563/563 |
| 3 | vectors and vector search | 335/335 |
| 4 | joins and subqueries | 307/307 |
| 5 | changing data, constraints, indexes | 432/432 |
| 6 | files and transactions | 288/288 |
| 7 | built-in text models, `embed()`, generated columns | no public tests; works for both models (checked against numpy references in `tools/`) |
| 8 | keyword (FTS5) and hybrid search, window functions | not started |
| 9 | errors agents can act on | codes, positions and name suggestions work; `minidb_schema` and `--describe` not done |
| 10 | branches | not started |

The checking build (sanitizers) reports no errors on any test.

Latest quick benchmarks (`python3 tests/bench.py --quick`, 2 cores, Intel
Xeon @ 2.10GHz, database file; 20,000 vectors of 384 dimensions):

| Benchmark | Time |
|---|---|
| exact top-10 search, 5 queries | 0.027 s |
| top-10 search with the (flat) index, 30 queries | 0.127 s, recall 1.0 |
| indexed search with a 50% filter, 15 queries | 0.041 s |
| `embed()` of a short query, minilm / potion | 5 ms / < 1 ms |
| 200 texts of 100 words into a generated `embed()` column, minilm / potion | 8.0 s / 0.01 s |
| 100,000 lookups by primary key (5,000 queries) | 11 s (no index access yet) |

## Build

```
./build.sh          # fast build: ./minidb
./build.sh check    # checking build with sanitizers: ./minidb-check
./build.sh unit     # unit tests in unittests/
```

`gcc` or `clang` is enough; nothing else is needed.

## Quick start

```
$ printf "CREATE TABLE docs (id INTEGER PRIMARY KEY, body TEXT,
>   body_vec VECTOR(384) GENERATED ALWAYS AS (embed(body)) STORED);
> INSERT INTO docs (body) VALUES ('my parcel never arrived'),
>   ('the weather is sunny today'), ('where is my package?');
> SELECT id, body FROM docs ORDER BY vec_distance_cosine(body_vec, embed('lost parcel')) LIMIT 2;
> " | ./minidb --json my.db
{"ok": true, "changes": 0}
{"ok": true, "changes": 3}
{"ok": true, "columns": ["id", "body"], "rows": [[1, "my parcel never arrived"], [3, "where is my package?"]]}
```

Without `--json` the output is a plain table for people. Without a path the
database lives in memory.

## Documentation

- [docs/USAGE.md](docs/USAGE.md): command line, JSON output, SQL, vectors,
  text models, switchable methods, error codes.
- [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md): source layout, builds, tests,
  benchmarks, tools, how to extend it.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): modules, areas and methods,
  memory rules, decisions. [docs/STORAGE.md](docs/STORAGE.md): file format.
- `SPEC.md` is the specification; `PROGRESS.md` and `EXPERIMENTS.md` are
  the working notes.
