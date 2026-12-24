# Proposal: text_index pair_runs
Status: dropped
Checked at: 8a765f3 (branched from main b2a513e; not merged with main 95540c8, which solved the same problem in another way while this was built)
Switch: MINIDB_FTS_PAIRS=runs (new, the default on this branch) | lazy (b2a513e's way) | 0 (no pairs); asks to become the default: no

## Why dropped
1. **What it was for is solved on main.** b2a513e ("word pairs … found when phrases ask
   for them") moved the making of the pairs into the timed part of two benchmarks (keyword
   0.019 -> 0.046 s, hybrid 0.019 -> 0.069 s at full size, below). 95540c8 makes them at
   the end of a load (`fts_pairs_loaded`): the benchmarks are back where they were.
2. **Runs are no better where the benchmarks measure.** A phrase's pair has to be copied
   together from every run (9-11 large and up to 36 small ones after the bench's load):
   13 us for each pair that is asked for the first time, about 0.4 ms of the keyword
   benchmark's 15 ms, where one sorted array of all pairs (main) costs nothing. With one
   array at the end, runs are main's way again; with several, the copy stays.
3. What runs do better is the load, which no benchmark times (see the next section).

## For main: the load since 95540c8 (not scored; measured while comparing)
One process, loaded as bench.py loads the keyword documents (200,000 documents, 400
INSERTs of 500 rows sent at once through the pipe), medians of 5 in turn, ms:

| | 7c6c3d3 | b2a513e | 95540c8 | this branch |
|---|---|---|---|---|
| load | 811 | 565 | 1013 | 643 |
| the bench's 200 keyword queries, first time | 12.3 | 36.8 | 11.7 | 13.6 |
| keyword part of the 30 hybrid queries, first time | 4.3 | 48.4 | 4.4 | 4.7 |
| 200 phrases nobody asked before | 6.7 | 6.6 | 6.7 | 8.9 |

The same load read from a file, whole process (medians of 5): b2a513e 815 ms, 95540c8
1274 ms (826 with `MINIDB_FTS_PAIRS=0`), 7c6c3d3 1162, this branch 907.

Why (traced with a line printed in `fts_pairs_loaded`, both ways of loading): all pairs
are made after the 25th of the 400 statements, at 12,500 rows and 137,176 words.
`out->more` only says whether the next statement is in memory whole; an INSERT of 45 KB
at the end of a 1 MB read is not, so the load looks finished there. From then on
`pairs.all` exists and every later row copies the lists of its pairs out of it
(`list_to_change`): 450 ms for the other 187,500 rows, more than 7c6c3d3 paid.
A way out that keeps main's design (not built): believe that a load has ended only when
nothing of the next statement is in memory either (bytes after the statement that
runs) and nothing waits at the input (`poll`), as `reader_over` and `input_over` look.
A load answered statement by statement (the client waits for each answer) would still
make the pairs at 50,000 words and copy lists from then on; runs do not (below).

## Idea
The pairs as sorted runs, one per range of slots, instead of one array of all (b2a513e:
none before phrases ask; 7c6c3d3: a hash lookup per neighbour while rows are loaded).
- A statement's rows get a small run right away (`fts_pairs_grown` in `add_rows`): one
  64-bit record per neighbour (both term ids and the slot), sorted by bytes (LSD radix,
  stable, so each pair's rows ascend), then the pairs as sorted keys with their rows.
- At 200,000 words (and a sixteenth of what is in large runs) the small runs are
  replaced by a large one sorted from the forward index: every word is sorted twice,
  the number of runs grows with the logarithm of the table.
- A phrase's pair: its pieces in all runs one after the other (slots ascend from run to
  run), plus the rows after the last run found from the rows that hold both words; kept
  as the pair's own list from then on (as on main). All runs are searched in step, with
  prefetches (8 us for 45 runs instead of 22-32).
- Rows after the runs need no upkeep unless their pair has a list of its own; rows in
  runs that change get lists of their own (as on main after `all`).
- An index made from the file, or packed, stays lazy: runs when finding pairs has cost
  half of making them (`MINIDB_FTS_PAIRS=lazy`: always so).

Approaches considered, besides: no pair lists at all (rows of the rarer word compared at
query time: `MINIDB_FTS_PAIRS=0` takes 31 ms for the bench's 200 queries instead of 11);
`make_all` on another thread (the second core is idle during the load: CPU 480 ms of 509
ms wall), not built.

## Results (2026-12-24, 2 cores, Intel Xeon 2.80 GHz Cascade Lake, no AMX; 200,000 documents)
bench.py, medians of 7 and of 5 (`tools/ab.py --bench keyword,hybrid`), s:

| Benchmark | 7c6c3d3 | b2a513e | 95540c8 | this branch |
|---|---|---|---|---|
| keyword | 0.019 / 0.020 | 0.044 | 0.019 | 0.021 / 0.022 |
| hybrid | 0.019 / 0.021 | 0.069 | 0.019 | 0.017 / 0.020 |

What making the pairs costs (thread CPU time, 2.2 million words): 391 small runs 29 ms,
9 large runs 32 ms (14-15 ns a word and sort; b2a513e's `make_all`, two bucket sorts over
3,000 terms: 44 ms once, 20 ns a word; 7c6c3d3's hash lookups: about 245 ms). The time
of a sort does not depend on the size of the run (25,000 to 3 million words: 28-38 ms in
all). Copying a pair from the runs: 13 us a pair (36 pairs, 85,785 rows in all).

Rows after the load (one process, medians of 3, ms; 95540c8 / this branch / 7c6c3d3):
20,000 more rows by 40 statements answered one by one 123 / 103 / 110; 200 times a row
and a phrase 136 / 151 / 146; 200 new phrases after them 8.9 / 14.7 / 11.8.

Commands to repeat them: `python3 tools/fts_pairs_ab.py NAME=PROGRAM[,VAR=VALUE] …` (the
one-process table), `python3 tools/ab.py -n 7 --bench keyword,hybrid PROGRAM …`.

## Tests
At 8a765f3 (on b2a513e):
- `tools/gate.sh` passes with the default (runs) and with `MINIDB_FTS_PAIRS=lazy` (full
  run 6388/6388, quick checking run 1820/1820, the probes, sql_regress).
- `tools/probe_fts_change.py` (postings against scan between random INSERTs, UPDATEs and
  DELETEs): 0 differ with `MINIDB_FTS_RUN_TOKENS` 100, 2,000, 30,000 and the default, for
  runs, lazy and 0, also on the checking build and with `--file`. The probe has teeth:
  without the upkeep of rows in runs, or with a run left out of the copy, it fails.
- `unittests/sql/fts_pair_runs.sql` (new): small runs, a large one, rows in runs changed,
  rows after the runs, a packed index; the answers are SQLite's fts5.
- `./build.sh threads` with 3,600 searches side by side between changes: no report (one
  found and fixed: `tf_full` written without need while others read it).
- `CC=clang ./build.sh` ok (the checking build's sanitizer library for clang is not on
  this machine; no gcc-12); `tools/warnings.sh`, `tools/macos.sh`, `tools/arm64.sh` ok.

## Changes
`src/fts_pairs.c` (rewritten: runs, their sort, lookup, upkeep), `src/fts_index_int.h`
(PairRun, FtsPairs), `src/fts_build.c` (4 lines: `fts_pairs_grown` after `add_rows`,
`lazy` for an index from the file or packed, upkeep only for slots in runs),
`tools/fts_pairs_ab.py`, `unittests/sql/fts_pair_runs.*` (new). Nothing in the file
format, `build.sh` or the core types.

## Risks and open points
- Not merged with 95540c8 (`fts_pairs_wanted` / `fts_pairs_loaded` and `pairs.base` would
  have to be written for runs).
- What may be reused: the packed-record radix sort is no faster than `make_all`'s bucket
  sorts on 3,000 terms, but does not grow with the number of terms and can make its
  pieces on several threads; `tools/fts_pairs_ab.py` and the regression file work on main
  as they are (the file passes there).

## Log (newest first)
2026-12-24 14:05 CET: main 95540c8 fetched: it makes the pairs at the end of a load;
benchmarks compared again (tables above), load traced. Dropped, for the reasons at the
top. Next experiment: another branch.
2026-12-24 13:05 CET: runs built; gate with runs and lazy, clang, probes, threads build.
2026-12-24 12:35 CET: found the regression of b2a513e while looking for the next
experiment.
