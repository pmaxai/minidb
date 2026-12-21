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

## State (2026-12-20 23:00 UTC)

| Stage | What | Public tests |
|---|---|---|
| 1 | basics, in memory | 507/507 |
| 2 | sorting, grouping, functions | 563/563 |
| 3 | vectors and vector search | 335/335 |
| 4 | joins and subqueries | 307/307 |
| 5 | changing data, constraints, indexes | 432/432 |
| 6 | files and transactions | 288/288 |
| 7 | built-in text models, `embed()`, generated columns | 147/147 (every vector's cosine with the reference ≥ 0.99997 with AMX bf16, 1.00000 in f32) |
| 8 | keyword (FTS5) and hybrid search, window functions | 1221/1221: window functions `row_number`, `rank`, `dense_rank`, `percent_rank`, `cume_dist`, `ntile`, `lag`, `lead`, `first_value`, `last_value`, `nth_value` work (also over `GROUP BY`, named `WINDOW w AS (…)`, frames `ROWS`/`RANGE`/`GROUPS` with `EXCLUDE`, and aggregates as window functions); FTS5 tables (`unicode61`, `trigram`; also in files) and `MATCH` (also the `t('query')` form) with SQLite's full query syntax, `bm25()`, `ORDER BY rank` and `highlight()` work and give SQLite's results and scores on random queries (a few queries with `NEAR` or `^` inside `NOT`/`OR` differ); a posting index (with each row's tokens as term ids, and adjacent word pairs for phrases) narrows `MATCH` to candidate rows and `ORDER BY rank LIMIT k` scores them in one pass; the hybrid query of the SPEC works (its CTE joins use automatic indexes and skip rows in neither CTE) |
| 9 | errors agents can act on, self-description | 101/101: codes, positions, hints and name suggestions (also for names inside subqueries that never run, as SQLite), `minidb_schema` and `--describe` (tables and indexes in creation order, also after a reopen) work |
| 10 | branches | 469/469: `CREATE`/`USE`/`DROP BRANCH`, `minidb_branches`, `--branch` work in memory and in database files: a branch shares its source's pages (100 branches of a 50 MB file: +0 bytes), changes cost space in proportion to what changed, a dropped branch's pages are reused |
| 11 | vector search at scale, recall targets | 426/426: `PRAGMA vector_recall` (and `MINIDB_VECTOR_RECALL`), `EXPLAIN QUERY PLAN` names the index, method and target; every target is answered exactly so far (an approximate search that trades recall for speed is the next exploration) |
| 12 | parameters, `--requests`, prepared statements | 210/210: `?`, `?NNN`, `:name`/`@name`/`$name`; one JSON request per line (`sql`+`params`/`many`, `prepare`/`run`/`close`) |
| 13 | SQL that applications need | 1155/1155: date/time functions, JSON functions and `json_each`/`json_tree`, `RETURNING`, upserts, views, savepoints, `printf`/`format`, math and string functions, collations `NOCASE`/`RTRIM` (columns, expressions, index and `UNIQUE` key columns) |
| 14 | edge machines | partly (`tests/edge.py`): `./build.sh portable` (x86-64-v2/ARMv8.0, AVX2/AVX-512/AMX picked at run time, benchmarks within noise of the fast build) and `MINIDB_THREADS` pass; not done: reading the file on demand (`mmap`, `MINIDB_MEMORY`), NEON kernels; ARM64 and old-CPU runs not checked here (no qemu) |

The checking build (sanitizers) reports no errors on any test. Random
broken SQL (`tools/fuzz.sh`), damaged database files
(`tools/fuzz_file.py`) and kills during writes find no crashes; input
past the limits (expressions 1000 levels tall, queries nested 200 deep,
256 MiB texts, 1.5 GB of statement memory, 512 MB of output) fails with
`too_complex`.

Indexes are used: lookups by rowid / `INTEGER PRIMARY KEY` and by indexed
columns (`=`, `IN (…)` lists and ranges), index nested-loop joins, and `ORDER BY … LIMIT`
that stops early when an index already gives the order; `IN (SELECT …)`
tests a hash set. `EXPLAIN QUERY PLAN` shows the path each query took,
including the vector and keyword top-k (see [docs/USAGE.md](docs/USAGE.md),
"Indexes and query plans"). Where SQLite's answer depends on its plan
(no `ORDER BY`, ties), minidb imitates the plan: rows in rowid order or
in the order of the index SQLite would walk (also backwards for `DESC`,
covering index scans), groups in `GROUP BY` order, joins looped in the
order SQLite's planner picks; probes in `tools/` compare with SQLite.

Latest full-size benchmarks (`python3 tests/bench.py`, 2026-12-20
~19:20 UTC, 2 cores, Intel Xeon @ 2.30GHz with AVX-512, VNNI and AMX,
database file; 200,000 vectors of 384 dimensions, 200,000 keyword
documents, 1,000,000 rows; also in `perf/results.csv`). The machine is
noisy (±25% between runs and hours); compare only runs made together.

| Benchmark | Time |
|---|---|
| exact top-10 search, 10 queries | 0.028 s (0.028–0.042 between runs) |
| top-10 search with the (ivf) index, 100 queries | 0.015 s, recall 1.0 (0.015–0.025 between runs) |
| indexed search, filter keeps 50% / 1%, 50 queries | 0.008 s / 0.013 s |
| building the vector index; inserting 10,000 vectors into it | 0.20 s; 0.041 s |
| `embed()` of a short query, minilm / potion | ~1 ms / < 1 ms |
| 2,000 texts of 100 words into a generated `embed()` column, minilm / potion | 4.2–5.1 s / 0.025–0.032 s |
| start + first query / start + first `embed()` | 0.001 s / 0.014–0.020 s |
| load 1,000,000 rows; 10,000 single-row inserts | 0.51 s; 0.94–1.08 s (one `fdatasync` each: ~100 µs here) |
| 50,000 lookups by primary key / by indexed column | 0.15 s / 0.42 s (0.15–0.19 / 0.41–0.60 between runs) |
| 1,000 range and `ORDER BY … LIMIT` queries | 0.035–0.051 s (aggregates over the slice read column copies kept in the index's order) |
| 100 joins of three tables; 5 `GROUP BY` over 1,000,000 rows | 0.035–0.039 s; 0.079–0.086 s (groups and aggregates from column copies) |
| keyword search, `ORDER BY rank LIMIT 10`, 200 queries over 200,000 documents | 0.025 s (SQLite FTS5 in-process: 1.1 s) |
| hybrid search (keyword + vector, rank fusion), 30 queries | 0.20 s (0.20–0.31 between runs), overlap 1.0 (its query texts were embedded just before: recent results are reused; the vector part is ~90%: real-text queries are far from the bench's synthetic clusters, so the int8 pass reads every row) |
| 1M x 384 vectors (vec1m, file, 50 queries; 2026-12-21 00:00 UTC) | scan 0.68-0.78 s; index build 1.35 s; indexed top-10 0.021-0.024 s (exact at every recall target with ivf, recall 1.0); filters 10% / 1% / 0.1%: 0.030 / 0.028-0.056 / 0.011-0.041 s (the larger numbers: first use of a column copy) |

Vector search is exact everywhere. The `ivf` index (default) clusters
the vectors and reads only the lists that can hold a closer row (a
triangle-inequality bound), so its answers are the full scan's. Scans
without an index read compact copies of the vectors first (4-bit, then
8-bit for the rows still in the race): every row gets a rigorous
distance interval, and only rows that can still make the top k get
their exact distance (method `sq8`); `WHERE` terms like `cat = 7`
read contiguous copies of the numeric columns instead of every row
(method `columns`). Distances sum in 32-bit floats
over blocks of 32 values and the blocks in 64-bit (`avx2_f32b`). The
minilm model runs its matrix products on AMX tiles in bf16 where the
processor has them (`bert_amx`; vectors within cosine 0.99997 of the
reference), else in f32 with AVX2; the texts of one `INSERT` are
embedded on both cores at once.

## Build

```
./build.sh          # fast build: ./minidb
./build.sh check    # checking build with sanitizers: ./minidb-check
./build.sh portable # ./minidb for every processor of this architecture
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
