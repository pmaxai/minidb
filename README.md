# minidb

minidb is a small SQL database engine for AI agents, written in C17 with
no libraries beyond libc and POSIX. One program keeps a whole database in
one file and understands SQL the way SQLite does. On top of that it has
search by meaning (vectors, exact or with a recall target), keyword search
(FTS5 tables, `MATCH`, `bm25`, `highlight`, `snippet`) and both together, built-in
text models that turn text into vectors without any outside service,
branches for trying changes safely, a server for many clients, and error
messages that say how to fix the problem.

## State (2026-12-31 08:50 UTC)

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
| 14 | edge machines (`tests/edge.py`) | portable build, thread limit and memory limit pass, on x86-64 and (since 2 January 2027) on a real ARM64 machine, where every public test passes in both builds |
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
2-5 times as long, short ones about as long; on ARM64 with the matrix
products of ARMv8.6 where the processor has them). What is made from a table (column copies, int8 copies, the index's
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
on the ARM64 machine below it is 1.2, and 1 with filters; finer lists do not help (a query's nearest rows are spread over its whole
data cluster, see EXPERIMENTS.md). `python3 tools/spec_ratios.py` checks
these rules on benchmark results.

Latest full-size benchmarks (`python3 tests/bench.py`, three runs in turn
with an older version at 02:00 UTC on 2026-12-29, lowest to highest, 2 cores, Intel Xeon @
2.30GHz with AVX-512, VNNI and AMX, database file; also in
`perf/results.csv`). The machine is noisy (±25% between runs and hours;
in the evening it was a tenth to a half slower, for the older version, too);
compare only runs made together. A single run at 08:50 UTC on 2026-12-31 gave
the same within an eighth. The second column: three runs at 14:30 UTC on 2027-01-02 on a
2-core ARM64 machine (Cortex-A78, 3.37 GHz, with I8MM and BF16), where times of 50 ms and more
repeat within a few percent, shorter ones vary by up to a half and more.

| Benchmark | Xeon, AVX-512 + AMX | ARM64 |
|---|---|---|
| 200,000 × 384 vectors: exact top-10 without an index, 10 queries | 0.001 s | 0.001 s |
| building the vector index; inserting 10,000 vectors into it | 0.024–0.025 s (the load already clustered them); 0.052–0.054 s | 0.052–0.054 s; 0.019–0.022 s |
| top-10 with the index, 100 queries; filter keeps 50% / 1%, 50 queries | 0.004–0.005 s, recall 0.979; 0.002–0.003 / 0.004 s | 0.006 s, recall 0.982; 0.002–0.004 / 0.006 s |
| 1,000,000 × 384: exact without an index, 50 queries; building the index | 0.007–0.012 s; 0.058–0.061 s | 0.006–0.008 s; 0.092–0.094 s |
| … recall target 0.95: no filter / 10% / 1% / 0.1% kept | 0.004–0.005 / 0.003–0.004 / 0.003–0.004 / 0.003 s, recall 0.97–1 | 0.004 / 0.003–0.004 / 0.002–0.003 / 0.003–0.004 s, recall 0.98–1 |
| … target 0.99: no filter / 10% / 1% / 0.1% kept | 0.004–0.006 / 0.003–0.004 / 0.003 / 0.002–0.003 s, recall 0.998–1 | 0.005 / 0.003 / 0.002–0.003 / 0.003 s, recall 0.996–1 |
| … exact with the index: no filter / 10% / 1% / 0.1% kept | 0.006 / 0.003 / 0.002–0.003 / 0.002–0.003 s | 0.005 / 0.003–0.004 / 0.002 / 0.003–0.004 s |
| `embed()` of a new short text, minilm / potion | 0.2 ms / 0.1 ms | 0.5–0.7 ms / 0.1 ms |
| 2,000 texts of 100 words into a generated `embed()` column, minilm / potion | 1.8–2.0 s / 0.024 s | 9.5–9.6 s / 0.022–0.026 s |
| keyword search, `ORDER BY rank LIMIT 10`, 200 queries over 200,000 documents | 0.014–0.015 s | 0.010–0.013 s |
| hybrid search (keyword + vector, rank fusion), 30 queries | 0.010–0.011 s, overlap with the exact result 1.0 | 0.011–0.013 s, overlap 1.0 |
| start + first query / start + first `embed()` | 0.001–0.002 s / 0.008 s | 0.001 s / 0.008–0.010 s |
| load 1,000,000 rows; 10,000 single-row inserts | 0.30–0.33 s; 0.025–0.032 s (they wait in the input and share syncs) | 0.23–0.24 s; 0.030–0.037 s |
| 50,000 lookups by primary key / by indexed column / prepared | 0.189–0.199 / 0.418–0.462 / 0.157–0.175 s (bound by the client) | 0.206–0.212 / 0.353–0.368 / 0.156–0.167 s |
| 1,000 range and `ORDER BY … LIMIT` queries; 100 joins of three tables; 5 `GROUP BY` over 1,000,000 rows | 0.019–0.025; 0.005–0.008; 0.044–0.059 s | 0.014–0.015; 0.006–0.011; 0.032–0.035 s |
| server: a lookup, one client; 8 clients; single-row inserts, one / 8 clients | 33–39 µs; 1.42–1.86 million/s (pipelined); 4,800–8,600 / 19,900–23,300 per second | 20 µs; 1.34–1.41 million/s; 12,600–14,500 / 23,400–26,000 per second |

On the ARM64 machine 8 clients that commit get 1.6–2.1 times as many commits through as one
(the benchmark asks for 3): one client alone is 1.5 to 3 times as fast there as on the Xeon.

Changing one row of 1,000,000 by its key (`UPDATE`, `INSERT OR REPLACE`,
upserts) takes 0.02–0.15 ms in memory and about 0.1 ms with its commit to a
file; a `DELETE` 0.4 ms.

A new process with one question on a large file: a row by key or an
indexed value about 2–5 ms in 1,000,000 rows, a vector search 4 ms, a
keyword search 5–10 ms and a hybrid search 5 ms in 200,000 documents; the
first `embed()` of a process 8–14 ms. Questions that wait in its input
together are answered side by side, also while the tables are still in the
file: 30 vector searches over 200,000 vectors take a new process 51 ms, 300 take 180 (ARM64, 2 cores). Searches joined with the documents of the
chunks, filtered by their columns or by a keyword search, take 1–5 ms there in
96,000 chunks; scores made of distance and `bm25()` over 26,000 hits 2 ms once
the tables are in memory. In 200,000 chunks of 25,000 documents the best chunk per
document, the nearest few of each language or a score with a bonus for new documents
take 7-35 ms as a process's first question, 2-10 ms later; the 20 newest of 150,000
orders with their customers and items 6 ms and 0.6 ms, without an index on the date.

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
