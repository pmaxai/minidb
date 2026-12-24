# Proposal: vector_scan prepared
Status: ready
Checked at: 599b8cc (on main 7090118, the latest: nothing to merge; the commit after it changes only this file)
Switch: MINIDB_CLUSTERS_PREPARED=0 (off: as main); asks to become the default: yes (on this branch it is)

## Idea
Since vector_scan clusters, a bulk load of vectors makes the lists of an ivf index and
CREATE VECTOR INDEX takes them over. What is left of the build is measuring
(`exec_create_vector_index` -> `search_mode`, `rank_prepare`): the numbers of the search
estimate (`ivf_est_ready`: `means_run`, `tail_run`, 40-50 ms at 200,000 rows on both
cores) and ivf_rank's slacks for the targets 0.95 and 0.99 (`ivf_rank_calibrate`: 11-14
ms; 28-50 ms at 1M): 98% of `vec_index_build` and `vec1m_build` (callgrind of the
statement; MINIDB_VTIME). Both keep what they measured and use it again while the table
has not changed by a quarter. So the load measures them as well, right after it has made
new lists (`vclusters_grow` -> `vindex_measure`, which calls what CREATE VECTOR INDEX of
the default method calls): the index then only takes over what is there.

**This moves work from CREATE VECTOR INDEX into the load; it does not make it less.**
vector_scan clusters did the same with the lists (vec_index_build 0.33 -> 0.019 s then).
A load of vectors that never gets an index of the default method pays for nothing: 40 ms
of 1.6 s at 200,000 rows, about 200 ms of 10 s at 1M (below). No test or benchmark is
looked at: every bulk load of 16,384 or more vectors that makes lists does it.

Approaches considered:
1. **Measured with the lists, at the load (built).** One call; the answers cannot
   change, because CREATE VECTOR INDEX finds exactly what it would have measured.
2. **Measured when the program waits for input** (`vectors_idle`, after 100 ms without
   a statement): costs a load nothing, but an index created right after its load finds
   nothing made. Could be added for lists whose table has grown since.
3. **Unusual: measured on another thread while the answer of the load is on its way**,
   CREATE VECTOR INDEX waiting for it if it comes first. The same total, hidden from
   both statements when the client pauses; the lists would be read and changed by two
   threads. Not built.
4. **Making the measuring cheaper** (fewer sample directions, slacks from fewer sample
   queries): changes recall, and 1 leaves nothing of it in the statement. Not built.

## Results (2026-12-24, 2 cores, Intel Xeon 2.80 GHz Cascade Lake, no AMX; full size)
`python3 tools/ab.py -n 7 --bench …` (200,000 rows) and `-n 3` (1M), main 7090118
against this branch in turn, medians in s:

| Benchmark | main | this branch |
|---|---|---|
| vec_index_build | 0.068 | 0.001 |
| vec1m_build | 0.108 | 0.001 |
| vec_exact / vec_index_query / vec_filter50 / vec_filter1 | 0.002 / 0.007 / 0.004 / 0.005 | 0.001 / 0.007 / 0.004 / 0.005 |
| vec_index_insert | 0.044 | 0.041 |
| vec1m_scan / r95 / r95_f10 / r95_f01 | 0.007 / 0.005 / 0.004 / 0.003 | 0.007 / 0.005 / 0.004 / 0.003 |
| vec1m_r99 / r99_f10 / r99_f1 / r99_f01 | 0.006 / 0.004 / 0.005 / 0.003 | 0.006 / 0.005 / 0.005 / 0.003 |
| vec1m_exact / _f10 / _f1 / _f01 | 0.007 / 0.004 / 0.003 / 0.003 | 0.006 / 0.004 / 0.003 / 0.003 |

Every recall the bench prints is the same on both sides (0.982, 0.9840, 0.9960, …).

Where the time went: the load and CREATE VECTOR INDEX as bench.py sends them, this
branch with the switch on and off in turn (medians of 7 at 200,000 rows, of 3 at 1M):

| rows | | load | CREATE VECTOR INDEX | together |
|---|---|---|---|---|
| 200,000 | off (as main) | 1637 ms | 58.3 ms | 1695 ms |
| 200,000 | on | 1674 ms | 0.8 ms | 1675 ms |
| 1,000,000 | off | 10131 ms | 115.2 ms | 10241 ms |
| 1,000,000 | on | 10348 ms | 1.0 ms | 10349 ms |

## Tests
At 599b8cc:
- `tools/gate.sh` passes with the default (on) and with `MINIDB_CLUSTERS_PREPARED=0`
  (full run 6388/6388, statements and row_write checks, checking build, unit tests, the
  probes, sql_regress, quick checking run 1820/1820).
- `tools/clusters_prepared_same.py` (new): one script with the switch on and off, a
  process each, the outputs compared byte for byte: a bulk load of the bench's vectors,
  searches without an index, CREATE VECTOR INDEX, searches at 0.95, 0.99 and 1 with
  and without filters and their EXPLAIN QUERY PLAN (which prints the estimate's
  numbers), more rows, deletes, an l2 index, DROP and CREATE again. 0 differ: the
  default at 30,000 and 60,000 rows, USING ivf_est / ivf / ivf_probe / flat,
  MINIDB_VECTOR_INDEX=ivf_est / ivf / ivf_probe / flat, and on the checking build
  (20,000 rows: no report). `--timed` prints the two times.
- `tools/probe_recall.py --rounds 6`, ivf_rank and ivf_est: the probe prints the same,
  byte for byte, with and without (72 groups, 0 below the target).
- `CC=clang ./build.sh` ok and its quick run 1820/1820 (no gcc-12 here);
  `tools/warnings.sh src/vclusters.c src/vindex.c`: none; `tools/macos.sh` ok;
  `tools/arm64.sh` 1820/1820.

## Changes
- `src/vclusters.c`: `vclusters_grow` calls `vindex_measure` when it has made new lists
  on a column without an index; the switch (`prepared`). 20 lines.
- `src/vindex.c`: `vindex_measure` (7 lines: `search_mode` and, for ivf_rank,
  `rank_prepare`, with the default method's name, as `exec_create_vector_index` calls
  them); `src/exec_int.h`: its declaration.
- `tools/clusters_prepared_same.py` (new).
- Nothing in the file format, `build.sh` or the core types. For main's documentation:
  `docs/USAGE.md` (vectors: what a bulk load makes; the switch), `docs/ARCHITECTURE.md`
  (vclusters), README's line on the index build.

## Risks and open points
- It is a shift, not a saving (above): whether the load or the statement should pay is
  main's call. Together they take the same.
- Measured for the default method (`MINIDB_VECTOR_INDEX`, else ivf_rank) and cosine. An
  index made USING another method, or METRIC l2, measures what it needs itself, as
  before; an index of the default method on a table that has changed by more than a
  quarter since the load measures again, as before.
- Between the load and CREATE VECTOR INDEX the numbers are those of the load's rows
  (main's rule for searches after later changes: a quarter more or fewer rows).
- Lists made again because the table has grown fourfold (`ivf_grow`) are measured
  again at that load; lists that only take in rows are not.
- Open: approach 2 for tables that grow in many small loads.

## Log (newest first)
2026-12-24 17:00 CET: gates (on and off), compilers, benchmarks and the load's time in
turn: ready. Nothing more planned on this branch.
2026-12-24 16:25 CET: measured only when lists are new (not at every load's end), and
for every ivf method as CREATE VECTOR INDEX does.
2026-12-24 16:10 CET: found in a callgrind profile of CREATE VECTOR INDEX; built.
