# minidb

minidb is a small SQL database engine for AI agents, written in C17 with
no libraries beyond libc and POSIX. One program keeps a whole database in
one file and understands SQL the way SQLite does. On top of that it has
search by meaning (vectors, exact or with a recall target), keyword search
(FTS5 tables, `MATCH`, `bm25`, `highlight`, `snippet`) and both together, built-in
text models that turn text into vectors without any outside service,
branches for trying changes safely, a server for many clients, and error
messages that say how to fix the problem.

## State (2026-12-28 06:30 UTC)

All public tests pass, in the fast build and in the checking build
(sanitizers), with every switchable method:

| Stage | What | Public tests |
|---|---|---|
| 1 | basics, in memory | 507/507 |
| 2 | sorting, grouping, functions | 563/563 |
| 3 | vectors and vector search | 335/335 |
| 4 | joins and subqueries | 307/307 |
| 5 | changing data, constraints, indexes | 432/432 |
| 6 | files and transactions | 288/288 |
| 7 | built-in text models, `embed()`, generated columns | 147/147 (cosine with the reference vectors: 0.9996 on average, at worst 0.997; bf16 and f32 methods 0.99997 and 1.00000) |
| 8 | keyword (FTS5) and hybrid search, window functions | 1221/1221 |
| 9 | errors agents can act on, self-description | 101/101 |
| 10 | branches | 469/469 |
| 11 | vector search at scale, recall targets | 426/426 |
| 12 | parameters, `--requests`, prepared statements | 210/210 |
| 13 | SQL that applications need (dates, JSON, upserts, views, savepoints, collations, row values, UPDATE … FROM, RIGHT/FULL joins, STRICT tables …) | 1155/1155 |
| 14 | edge machines (`tests/edge.py`) | portable build, thread limit and memory limit pass; the ARM64 code is only checked on a model of its instructions (`tools/arm64.sh`): no such machine here |
| 15 | several programs on one file | 135/135 |
| 16 | server (`./minidb serve`) | 92/92 |

Beyond the public tests, probes in `tools/` compare random SQL with
SQLite, searches with slower ways of finding the same, and processes and
server clients with a model; a fuzzer, damaged files and kills during
writes find no crashes. Input past the limits (expressions 1000 levels
tall, queries nested 200 deep, 256 MiB texts, 1.5 GB of statement memory,
512 MB of output) fails with `too_complex`.

How searches work: vectors of a large load are clustered while they are
inserted, so also searches without an index read only the clusters that
can hold a closer row, exactly; a vector index (`ivf_rank`) with a recall
target below 1 (default 0.95) stops as soon as its estimate of what is
still missing allows, with filters tested on the way. Keyword searches
score candidates from an index of words. All of these are stored in the
file: a new process answers from the pages it needs, without reading the
table. The text model runs in 8 bits on AMX tiles where the processor has
them, else with AVX-512 VNNI, AVX2 or NEON (texts of 100 words then take
2-5 times as long, short ones about as long). What is made from a table (column copies, int8 copies, the index's
lists) keeps the rows it had through appends and closes the gaps of
deleted ones: on 1,000,000 vectors a search right after an INSERT takes
about 0.6–1.1 ms, after a DELETE 1–3.4 ms (0.3 ms without a write).

Statements beyond the benchmarks are looked at, too: `tools/probe_slow.py`
runs random queries here and in sqlite3 and lists those that are much
slower here. Searches over joins and by groups, scores made of distances,
near-duplicates of a table in itself, views, subqueries, windows, feeds
made of several tables and joins of any kind read only what the answer
needs where an index, a cluster or a LIMIT allows it.

Not met yet: stage 11 asks that a search at recall 0.95 be 10 times
faster than an exact one (3 times at 0.99). On the benchmark's clustered
million vectors the exact search reads the same few lists as the
approximate one (about 0.2 ms against 0.1 ms per query, at 0.95 and at 0.99), so the ratio is about 2 (1.3–2 with filters keeping 10% or 1%);
finer lists do not help (a query's nearest rows are spread over its whole
data cluster, see EXPERIMENTS.md). `python3 tools/spec_ratios.py` checks
these rules on benchmark results.

Latest full-size benchmarks (`python3 tests/bench.py`, six runs one after
the other at 06:20 UTC on 2026-12-28, lowest to highest, 2 cores, Intel Xeon @
2.30GHz with AVX-512, VNNI and AMX, database file; also in
`perf/results.csv`). The machine is noisy (±25% between runs and hours);
compare only runs made together.

| Benchmark | Time |
|---|---|
| 200,000 × 384 vectors: exact top-10 without an index, 10 queries | 0.001 s |
| building the vector index; inserting 10,000 vectors into it | 0.025–0.027 s (the load already clustered them); 0.054–0.062 s |
| top-10 with the index, 100 queries; filter keeps 50% / 1%, 50 queries | 0.005–0.006 s, recall 0.979; 0.003 / 0.004–0.008 s |
| 1,000,000 × 384: exact without an index, 50 queries; building the index | 0.007–0.012 s; 0.062–0.096 s |
| … recall target 0.95: no filter / 10% / 1% / 0.1% kept | 0.004–0.007 / 0.003–0.005 / 0.003–0.005 / 0.003–0.004 s, recall 0.97–1 |
| … target 0.99: no filter / 10% / 1% / 0.1% kept | 0.004–0.006 / 0.003–0.005 / 0.003–0.005 / 0.002–0.004 s, recall 0.998–1 |
| … exact with the index: no filter / 10% / 1% / 0.1% kept | 0.006–0.010 / 0.003–0.005 / 0.002–0.003 / 0.002–0.003 s |
| `embed()` of a new short text, minilm / potion | 0.2–0.3 ms / 0.1 ms |
| 2,000 texts of 100 words into a generated `embed()` column, minilm / potion | 2.0–3.5 s / 0.022–0.030 s |
| keyword search, `ORDER BY rank LIMIT 10`, 200 queries over 200,000 documents | 0.012–0.019 s |
| hybrid search (keyword + vector, rank fusion), 30 queries | 0.009–0.014 s, overlap with the exact result 1.0 |
| start + first query / start + first `embed()` | 0.001–0.002 s / 0.008–0.011 s |
| load 1,000,000 rows; 10,000 single-row inserts | 0.31–0.38 s; 0.025–0.026 s (they wait in the input and share syncs) |
| 50,000 lookups by primary key / by indexed column / prepared | 0.191–0.214 / 0.463–0.492 / 0.156–0.200 s (bound by the client) |
| 1,000 range and `ORDER BY … LIMIT` queries; 100 joins of three tables; 5 `GROUP BY` over 1,000,000 rows | 0.020–0.027; 0.006–0.009; 0.050–0.073 s |
| server: a lookup, one client; 8 clients; single-row inserts, one / 8 clients | 39–44 µs; 1.20–1.70 million/s (pipelined); 4,000–6,700 / 14,900–20,700 per second |

Changing one row of 1,000,000 by its key (`UPDATE`, `INSERT OR REPLACE`,
upserts) takes 0.02–0.15 ms in memory and about 0.1 ms with its commit to a
file; a `DELETE` 0.4 ms.

A new process with one question on a large file: a row by key or an
indexed value about 2–5 ms in 1,000,000 rows, a vector search 4 ms, a
keyword search 5–10 ms and a hybrid search 5 ms in 200,000 documents; the
first `embed()` of a process 8–14 ms. Searches joined with the documents of the
chunks, filtered by their columns or by a keyword search, take 1–5 ms there in
96,000 chunks; scores made of distance and `bm25()` over 26,000 hits 2 ms once
the tables are in memory.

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
  [docs/FTS.md](docs/FTS.md): keyword search design .
- `SPEC.md` is the specification; `PROGRESS.md` and `EXPERIMENTS.md` are
  the working notes.
