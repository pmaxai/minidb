# minidb

minidb is a small SQL database engine for AI agents, written in C17 with
no libraries beyond libc and POSIX. One program keeps a whole database in
one file and understands SQL the way SQLite does. On top of that it adds
search by meaning (vectors), built-in text models that turn text into
vectors without any outside service, and error messages that say how to
fix the problem, and branches for trying changes safely (stored in the
database file, copy-on-write). Keyword search (FTS5 tables, `MATCH`,
`bm25`/`rank`, `highlight`) and hybrid search work, with a keyword
(posting) index.

## State (2026-12-19)

| Stage | What | Public tests |
|---|---|---|
| 1 | basics, in memory | 507/507 |
| 2 | sorting, grouping, functions | 563/563 |
| 3 | vectors and vector search | 335/335 |
| 4 | joins and subqueries | 307/307 |
| 5 | changing data, constraints, indexes | 432/432 |
| 6 | files and transactions | 288/288 |
| 7 | built-in text models, `embed()`, generated columns | no public tests; works for both models (checked against numpy references in `tools/`) |
| 8 | keyword (FTS5) and hybrid search, window functions | window functions `row_number`, `rank`, `dense_rank`, `percent_rank`, `cume_dist`, `ntile`, `lag`, `lead`, `first_value`, `last_value`, `nth_value` work (also over `GROUP BY`, and named `WINDOW w AS (…)`; no explicit frames yet); FTS5 tables (`unicode61`, `trigram`; also in files) and `MATCH` (also the `t('query')` form) with SQLite's full query syntax, `bm25()`, `ORDER BY rank` and `highlight()` work and give SQLite's results and scores on random queries (a few `NOT` queries differ); a posting index narrows `MATCH` to candidate rows; the hybrid query of the SPEC works (its CTE joins use automatic indexes) |
| 9 | errors agents can act on, self-description | codes, positions, hints and name suggestions (also for names inside subqueries that never run, as SQLite), `minidb_schema` and `--describe` (tables in creation order) work |
| 10 | branches | `CREATE`/`USE`/`DROP BRANCH`, `minidb_branches`, `--branch` work in memory and in database files: a branch shares its source's pages (100 branches of a 50 MB file: +0 bytes), changes cost space in proportion to what changed, a dropped branch's pages are reused; no public tests (checked by `tools/probe_branch_file.py`: file = in-memory answers) |

The checking build (sanitizers) reports no errors on any test.

Indexes are used: lookups by rowid / `INTEGER PRIMARY KEY` and by indexed
columns (`=`, `IN (…)` lists and ranges), index nested-loop joins, and `ORDER BY … LIMIT`
that stops early when an index already gives the order (see
[docs/USAGE.md](docs/USAGE.md), "Indexes and query plans").

Latest quick benchmarks (`python3 tests/bench.py --quick`, 2026-12-19
07:00 UTC, 2 cores, Intel Xeon @ 2.10GHz with AVX-512, database file;
20,000 vectors of 384 dimensions; history in `perf/results.csv`). The
machine is noisy (±20% between runs; the 2.10 GHz machine is slower than
the 2.30 GHz one of earlier runs), and the first queries after a bulk
insert are slower than later ones (the 5 exact queries are mostly that
warm-up); compare only runs made together.

| Benchmark | Time |
|---|---|
| exact top-10 search, 5 queries | 0.037 s |
| top-10 search with the (flat) index, 30 queries | 0.120 s, recall 1.0 |
| indexed search, filter keeps 50% / 1%, 15 queries | 0.040 s / 0.013 s |
| inserting 1,000 vectors into the indexed table | 0.007 s |
| `embed()` of a short query, minilm / potion | 4 ms / < 1 ms |
| 200 texts of 100 words into a generated `embed()` column, minilm / potion | 5.8 s / 0.013 s |
| start + first query / start + first `embed()` | 0.025 s / 0.044 s |
| load 100,000 rows; 1,000 single-row inserts | 0.244 s; 0.148 s |
| 5,000 lookups by primary key / by indexed column | 0.035 s / 0.057 s |
| 100 range and `ORDER BY … LIMIT` queries | 0.035 s |
| 20 joins of three tables; 3 `GROUP BY` over 100,000 rows | 0.019 s; 0.032 s |
| keyword search, `ORDER BY rank LIMIT 10`, 50 queries over 20,000 documents | 0.044 s |
| hybrid search (keyword + vector, rank fusion), 10 queries | 0.270 s, overlap 1.0 |

Cosine and L2 distances sum in 32-bit floats over blocks of 32 values and
the blocks in 64-bit (method `avx2_f32b`, about 20% faster searches than
64-bit sums; distances agree to ~1e-8 relative). The texts of one `INSERT` are embedded on both cores at once; the full
benchmark (2,000 texts with minilm) takes about a minute, well inside
its 300 s limit.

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
  text models, branches, switchable methods, error codes.
- [docs/DEVELOPMENT.md](docs/DEVELOPMENT.md): source layout, builds, tests,
  benchmarks, tools, how to extend it.
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md): modules, areas and methods,
  memory rules, decisions. [docs/STORAGE.md](docs/STORAGE.md): file format.
  [docs/FTS.md](docs/FTS.md): keyword search design (stage 8: steps a–f done).
- `SPEC.md` is the specification; `PROGRESS.md` and `EXPERIMENTS.md` are
  the working notes.
