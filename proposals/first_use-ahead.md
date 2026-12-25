# Proposal: first_use ahead
Status: ready
Checked at: 33ef9c0 (merged with main at de14f83; the commit after it changes only this file)
Switch: MINIDB_FIRST_USE=ahead (new) | lazy (what main does); asks to become the default: yes (on this branch it is: first in `methods.c`)

## Idea
Two things about a table are made by the first statement that needs them, and that
statement waits for them. Measured on main after the SQL benchmarks' load of 1,000,000
rows and their indexes (in memory; one statement at a time, ms):

| First statement of its kind | first | again |
|---|---|---|
| `SELECT name FROM big WHERE id = …` | 9.5-10.7 | 0.2-0.35 |
| `SELECT grp % 50, count(*), sum(val), min(name) FROM big GROUP BY grp % 50` | 50-70 | 11-12 |

The lookup by rowid asks whether the rows are in rowid order and reads every row to find
out (`colidx_rowid_ordered`); the answer is carried from one version of a table to the
next (`table_touch_ordered`), but a table that was only ever appended to never had one.
The GROUP BY makes the column copies (area filter_scan) of the three columns it reads,
20 bytes a row each. The benchmark `group_by` is five such statements: 76-85 ms, of
which the copies are about 40; `pk_lookup` pays its 10 ms once in 230-300.

Method ahead:
1. An empty table is in rowid order: the first row put into a table sets the answer
   (`table_insert_bulk`), and appends with growing rowids carry it as they always did.
   Any other change still ends it (`table_touch`), so nothing new can be wrong.
2. When no input has come for 100 ms after a session changed rows (`db_idle`, where
   index data is written to the file and waiting vectors are placed already), the
   column copies of the tables in memory with 32,768 rows or more are made
   (`colcache_ahead`): number and text columns, at most 8 a table, on the waiting
   thread, two blocks of 4096 rows at a time with a look at the input between them
   (a statement that comes meanwhile waits well under a millisecond; the pass goes on
   at the next pause), not inside a transaction, not in the server, and no new copy
   when memory is short (`mem_full`). The copies are what the first statement would
   have made, by the function that makes them at a load of vectors (`cc_load_run`).

Approaches considered:
1. **Ahead in idle time (this).** Nobody waits.
2. **At the end of the load** (as tables with vectors do, `colcache_loaded`): the first
   query never waits, but the load does, 40-55 ms a million rows of three columns, and
   `load_rows` is timed: a shift of work.
3. **Unusual, not built: the copies written by the INSERT itself**, a value at a time
   as its row is made: no second pass over rows that have left the cache, but every
   INSERT pays for copies that may never be read.
Not done ahead: the copies in the order of an index that range aggregates use
(`ordcopy.c`: which column in which index's order is not known before a query asks;
`range` still makes one in its timed part, more cheaply from the copies that are there).

## Results (2026-12-25 01:00 UTC, 2 cores, Intel Xeon 2.10 GHz with AVX-512 and AMX, KVM guest)
Main de14f83 against this branch at 33ef9c0. `tests/bench.py --only
load_rows,pk_lookup,index_lookup,range,join3,group_by` (full size, database file), the
three programs in turn, five times each, times from its CSV; median (best) s:

| Benchmark | main | this branch | this branch, lazy |
|---|---|---|---|
| group_by | 0.0854 (0.0756) | 0.0411 (0.0388) x2.1 | 0.0789 (0.0745) |
| range | 0.0275 (0.0231) | 0.0212 (0.0173) x1.3 | 0.0269 (0.0213) |
| pk_lookup | 0.302 (0.271) | 0.284 (0.256) | 0.280 (0.266) |
| load_rows | 0.396 (0.369) | 0.399 (0.371) | 0.404 (0.373) |
| index_lookup | 0.533 (0.490) | 0.534 (0.458) | 0.527 (0.498) |
| join3 | 0.0083 (0.0071) | 0.0073 (0.0071) | 0.0070 (0.0063) |
| pk_lookup_prepared | 0.253 (0.234) | 0.232 (0.213) | 0.221 (0.208) |

(The same three times each at 00:05 UTC, main bd282b1: group_by 0.0858 -> 0.0433, range
0.0258 -> 0.0209.) pk_lookup's 10 ms are inside its noise here; one statement at a
time after the load and a pause (`first statement / again`, ms):

| | main | this branch |
|---|---|---|
| lookup by rowid | 9.6 / 0.30 | 0.54 / 0.22 |
| count and sum of a range of an index | 0.48 / 0.33 | 0.29 / 0.27 |
| GROUP BY grp % 50 with count, sum, min of a text | 69.5 / 19.2 | 12.8 / 11.4 |

The pass over 1,000,000 rows of three columns takes 40-55 ms of the waiting thread,
once; after a change of a few rows it compares 1,000,000 pointers a column (a few ms).

## Tests
At 33ef9c0:
- `tools/gate.sh`: ok with the default (ahead) and with `MINIDB_FIRST_USE=lazy` (full
  run 6388/6388, checking build, unit tests, probes, sql_regress, quick checking run).
  The same at 478d278, before main de14f83 was merged.
- `tools/probe_first_use.py` (new, in `tools/gate_probes.sh`): a table of 40,000 to
  140,000 rows is loaded, then changed and asked in bursts with pauses between them:
  none, shorter than the 100 ms, ending while the copies are made (0.101-0.13 s), longer.
  Lookups and ranges by rowid, filters, GROUP BY and aggregates over number and text
  columns, appends in rowid order and out of it, UPDATEs (also of the rowid), DELETEs,
  transactions. Each script with ahead and with lazy: the same bytes. 12 rounds: 1753
  statements, the copies made ahead 46 times, 0 differ; `--file` 6 rounds, `--bin
  ./minidb-check` 3 rounds, `--bin ./minidb-threads` 2 rounds: 0 differ, no report.
  (Two faults put in by hand, the order answer set at every insert and kept through
  every change, showed nothing: rows out of order are sorted back before a statement
  ends, so the answer was true anyway. The probe guards the copies' timing, not the
  order.)
- `tools/test_all_methods.sh`: 37 methods ok, ahead and lazy 1820/1820 each.
- `CC=clang ./build.sh` ok, its quick run 1820/1820 and the probe (at 478d278; no gcc-12
  here). `tools/warnings.sh src/colcopy.c src/exec.c src/catalog.c src/methods.c`: none.
  `tools/macos.sh` ok, `tools/arm64.sh` 1820/1820 (at 478d278).

## Changes
- `src/catalog.c` (+6 lines): the order answer at a table's first row.
- `src/colcopy.c` (+37), `src/colcache.h`: `colcache_ahead`, the copies in steps.
- `src/exec.c` (+24), `src/exec_int.h`: the idle step (`copies_ahead`), which runs when
  the session's `total_changes` has moved since the last complete pass; a trace line
  with MINIDB_FIRST_USE_TRACE=1.
- `src/methods.c`, `src/catalog.h`: the area `first_use` and `first_use_ahead()`.
- `tools/probe_first_use.py` (new), `tools/gate_probes.sh` (two lines; the merge with
  main put them next to the embed_queries probes).
Nothing in the file format, `build.sh` or the core types.

## Risks and open points
- Copies nobody reads cost memory, 20 bytes a row and column, for tables from 32,768
  rows on: 60 MB for the benchmark's table of a million rows and three such columns.
  A table with more than 8 such columns gets the first 8.
- The pass uses one core for 40-55 ms a million rows while the client may want it;
  it steps aside for input, not for other programs.
- Text columns are copied as their first 8 bytes (what min, max and comparisons read
  first); an index's order of a column is not made ahead (above).

## Log (newest first)
2026-12-25 01:05 UTC: main de14f83 merged (a conflict in the gate's list of probes: both
kept), both gates and the numbers at 33ef9c0: ready.
2026-12-25 00:10 UTC: copies in steps of two blocks, the probe, gates at 478d278.
2026-12-24 23:59 UTC: branch from main bd282b1 after measuring the first statements of
the SQL benchmarks; both parts work (group_by 0.086 -> 0.043 s).
