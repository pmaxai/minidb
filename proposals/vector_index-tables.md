# Proposal: vector_index tables
Status: ready
Checked at: fa06951 (merged with main at 1cef9bb)
Switch: MINIDB_IVF_SCAN=planes (the scan as it was) | ab (both, timed apart in one process); asks to become the default: yes (on this branch it is, wherever the processor has AVX2 and FMA)

## Idea
The searches below recall 1 (`ivf_rank`, `ivf_est`) read a list by scanning its rows'
first codes (one sign per dimension, `src/ivf_bits.h`): `bits_scan` takes, per row, a
population count for every 64-bit word and each of the query's 4 planes. On a processor
without AVX-512 VPOPCNTDQ (every AVX2 machine, and the AVX-512 ones before Ice Lake) that
is 75 cycles a row at 384 dimensions; with it 25 (main's comment in `bits_scan`). Here it
was the largest single part of an approximate search.

Approaches considered:

1. **Tables over columns (built).** A second copy of the first codes turned by 90
   degrees: per block of 64 rows one line of 64 bytes for every 8 dimensions (byte r =
   row r's signs of those 8 dimensions, two groups of 4). For a query, per group of 4
   dimensions the 16 possible partial sums of q, rounded to 0…127 in a common step: a
   16-byte table that fits a register. One `vpshufb` looks a group's entry up for 64 rows
   at once (32 with AVX2): 2 lookups and 3 adds per line. Expected: far fewer cycles a
   row, and a closer estimate (the query is rounded to a 127th of a group's range, not to
   4 bits a dimension). Costs: 60 bytes a row of memory, and tables to make per query.
2. **Planes with a byte-wise population count.** Keep the layout, replace `popcnt` per
   word by the `vpshufb` nibble count over 8 rows at a time. No new memory, but still 4
   planes × 6 words of work a row: perhaps 2× better, not 10×; the estimate stays coarse.
3. **Unusual: no first codes for short lists.** Read the 3-bit second codes directly
   (128 bytes a row) with VNNI byte products. Saves the scan, but reads twice the memory
   a row; pays only where the first codes prune little. Not built.
4. (Variant of 1) 8 dimensions per table of 256 entries with gathers: an order of
   magnitude slower than `vpshufb` per lookup. Not built.

Built: 1. `bits_cols_make` turns a list's codes into columns (when the index is built,
or at a list's first search after its members changed, under the cache set's build lock
as the lists' int8 copies are). `bits_tables` makes the query's tables at its first list
(AVX2: 3,000 cycles at 384 dimensions; a first plain version took 26,000 and made small
tables slower). `bits_scan_cols` is the kernel (AVX-512BW: 64 rows an instruction;
AVX2+FMA: 32; both give the same floats, `unittests/test_bits.c`). The walks
(`src/ivf_walk.c`) use it where they scanned by planes. A filter that keeps under a
quarter of the rows never scanned (its terms first, then both codes of the rows left) and
still does not: tried with the tables, at 1M rows that was 20% slower where 4% of the rows
pass, 9% slower at 10%, 6% faster at 20%. The slack of a row's lower bound takes the
tables' own rounding (`tround`), far smaller than the planes'. `ivf_rank` measures its
slack with the scan in use (a calibration remembers which).

The kernel alone (384 dimensions, lists of 500 rows, this machine): planes 74.5 cycles a
row, tables 6.0; rms error of the estimate against the sum with the query itself: planes
0.00422, tables 0.00046.

## Results (2026-12-24, machine: 2 cores, Intel Xeon 2.80 GHz model 85 (Cascade Lake: AVX-512 BW/VNNI, no VPOPCNTDQ, no AMX), bench data 384 dimensions)
In one process (`MINIDB_IVF_SCAN=ab`: every other search by planes, each way with the
slack `ivf_rank` measured with it; thread CPU time per search, 3 processes of 400 queries
each way; ratio = median of the processes' ratios). Recall = share of the exact answers'
rows found, same queries.

| Search | planes (main's default) | tables | | recall planes / tables |
|---|---|---|---|---|
| 1M, target 0.95 | 317 us | 236 us | x1.35 | 0.976 / 0.988 |
| 1M, target 0.99 | 378 | 279 | x1.36 | 0.9938 / 0.9958 |
| 1M, target 0.95, cat < 50 | 375 | 279 | x1.35 | 0.9995 / 1.0000 |
| 1M, target 0.95, cat < 10 (no scan either way) | 162 | 163 | x0.99 | 0.9992 / 0.9992 |
| 200k, target 0.95 | 120 | 103 | x1.17 | 0.982 / 0.984 |
| 200k, target 0.99 | 132 | 122 | x1.09 | 0.991 / 0.997 |
| 200k, target 0.95, cat < 50 | 139 | 118 | x1.17 | 0.9992 / 0.9995 |
| 60k, target 0.95 | 60 | 58 | x1.05 | 0.962 / 0.979 |
| 60k, target 0.99 | 71 | 64 | x1.12 | 0.997 / 0.993 |

Rows that got second codes / exact distances per search, 1M: 0.95: planes 458 / 40,
tables 465 / 41; 0.99: 759 / 70 and 619 / 70; cat < 50: 631 / 95 and 532 / 94.

`tests/bench.py` in turn with `MINIDB_IVF_SCAN=planes` and without (`tools/method_ab.py
ivf_scan planes tables`, medians; between processes this machine differs by 20-40% for
the same code, so only the direction counts): vec1m_build 0.222 -> 0.182 s (the
calibration's searches), vec1m_r95 0.0143 -> 0.0122, vec1m_r99 0.0134 -> 0.0123 (2 runs
each); vec_index_build 0.083 -> 0.082, vec_index_query 0.0160 -> 0.0161, vec_filter50
0.0066 -> 0.0058, vec_filter1 0.0068 -> 0.0066, vec_index_insert 0.063 -> 0.056 (4 runs
each).

Peak memory of loading 1M rows and building the index: 3219 MB with either scan (the
columns' 60 MB are not at the peak).

Commands to repeat them: `python3 tools/scan_ab.py --recall` (1M; `--rows 200000 --parts
0.95:,0.99:,0.95:_f50`; `--rows 60000 --parts 0.95:,0.99:`), `python3 tools/method_ab.py
ivf_scan planes tables -n 4 --only …`

## Tests
At fa06951 (main 1cef9bb merged, which has exp/vector_index-relsample: two conflicts,
in `vindex.c` and `ivf_search.c`, where both add an in-process comparison; all three
(`MINIDB_IVF_GROUPS`, `_SAMPLE`, `_SCAN` = ab) work side by side now). The gates, clang,
the sanitizer runs, the valgrind probe and the recall probes were repeated at this
commit; the thread sanitizer, the portability scripts and the unit tests ran at
6777557 or earlier (main debe268 and before):
- `tools/gate.sh` passes with the default (tables) and with `MINIDB_IVF_SCAN=planes`:
  full run 6388/6388, statements and row_write checks, checking build, the probes,
  sql_regress, quick checking run 1820/1820. Two of main's random probes failed once
  each on the way, and fail the same way on main (see Risks); the gate's steps after
  them were run again and passed.
- `CC=clang ./build.sh` ok; no gcc-12 here (gcc 13.3). `tools/warnings.sh` on the 7
  sources touched: no warnings; `tools/macos.sh` ok; `tools/arm64.sh` 1820/1820 (no
  kernel there: the planes).
- `./build.sh unit`: all ok. `unittests/test_bits.c` (new checks, 7 sizes from 64 to
  4096 dimensions: the tables against the exact sum, both kernels against the scalar
  formula float for float, rows kept and their order) also with all x86 code taken out
  (the plain tables).
- Recall, `tools/probe_recall.py --rounds 30` (360 groups, lists that grow and shrink):
  `ivf_est` 0 below the target by tables and by planes; `ivf_rank` 5 below by tables, 6
  by planes (seeds 20, 23, 30 as on main); `--file --rounds 10 --method ivf_rank`: 0.
- Sanitizers on the tables' path (the tests' vectors are too short for codes):
  `probe_recall.py` (both methods) and `probe_groups.py` (64 and 100 dimensions, cosine
  and l2) on `minidb-check`: no report. A script of 7 rounds of 1,000 inserts, 30
  searches, a DELETE of 1% and 30 searches on 30,000 rows × 384 (columns made again at a
  list's next search): the same answers serial, with parallel statements, on
  `minidb-check`, and on `minidb-threads` (no race reported); recall 0.979 (planes 0.985,
  target 0.95). `tools/probe_server.py --bin ./minidb-threads`: 0 problems.
- The AVX2 kernel in the engine: the portable build under valgrind (which hides AVX-512)
  ran `probe_groups.py` twice and that script: no error (after the line in `open_all`).

## Changes
- `src/ivf_bits.c/.h`: columns (`bits_cols_*`), tables (`bits_tables`), kernels
  (`bits_scan_cols`), BitQuery fields `q`, `tab`, `tstep`, `tzero`, `tround`.
- `src/ivf_int.h`, `src/ivf_lists.c`: `IvfList.cols` (own memory once a list grew),
  `Ivf.cols_block`, made in `fill_run`, dropped wherever `cok` is; `ivf_scan_mode`.
- `src/ivf_walk.c`: both walks scan by tables where the processor has the kernel.
- `src/ivf_rank.c`, `src/ivf_int.h`: a calibration remembers the scan it was measured with
  (in memory only).
- `src/vindex.c`, `src/ivf_search.c`: `MINIDB_IVF_SCAN=ab` for timing (as
  `MINIDB_IVF_GROUPS=ab`; the pair's flag is now set before the search takes its slack,
  and what a calibration counted no longer lands in the first timed search's counts).
- `src/ivf_est_groups.c` `open_all`: one line, not about tables (see Risks).
- `tools/scan_ab.py` (new), `unittests/test_bits.c`.
- Nothing in the file format (the columns are made from the codes in memory), `build.sh`
  or the core types.

## Risks and open points
- Memory: +60 bytes a row at 384 dimensions (48 of signs, 12 of numbers) next to the 64
  bytes of first codes, which stay (the few-rows path and the refinement read them by
  row): +60 MB at 1M rows, 4% of the vectors' size. With `MINIDB_IVF_SCAN=planes`: none.
- Measured only on a processor without VPOPCNTDQ. With it (main's machine) the planes
  take 25 cycles a row by main's comment, so a gain is expected there too, but smaller:
  `python3 tools/scan_ab.py --recall` says.
- The answers differ a little from the planes' (59 of 400 at 0.95, 18 of 400 at 0.99:
  other rounding of the estimates); recall was not lower in any part measured.
- `tools/probe_recall.py --rounds 30 --method ivf_rank` has groups below their target
  with either scan (seeds 20, 23, 30: 5 by tables, 6 by planes; the same seeds on main,
  reported before): not from this change.
- Found on the way, in the groups' code that is on main (from exp/vector_index-tree, so
  mine): `ivf_est_begin` takes its arrays without zeroes when the groups are used, and
  `open_all` then let `est_fill_all` read the last block's lanes past the lists from
  `qc`, never written (valgrind: "use of uninitialised value" in `within`, with
  `MINIDB_IVF_GROUPS=8` on 9,000 rows). No answer depends on it (those lanes have no
  rows, and the table index made from them is bounded), but it is fixed here with one
  line in `open_all`; it can be taken alone.
- One of the gate's random probes failed on the first run with planes, and fails the same
  way on main 3b7d08c: `python3 tools/probe_index_values.py --file --rounds 25 --seed
  70136` (its seed 70159: `SELECT id, b FROM t WHERE b COLLATE NOCASE IN ('zz', 'K28',
  'Abcdefghi') ORDER BY b DESC LIMIT 3` in a process of its own gives three 'zz' rows
  where the other run gives two 'zz' and a 'Zz': 2 of 2584 statements differ).
- The default's gate at fa06951 stopped at main's file fuzzer, which fails the same way
  on main 1cef9bb, also on an idle machine: `python3 tools/fuzz_file.py --bin
  ./minidb-check --rounds 100 --seed 79720` -> "PROBLEM 79 fields timeout" (a damaged
  file that keeps the engine busy for more than 60 s).
- `bits_query` itself takes 15,600 cycles a query (5.6 us of a 100-240 us search); its
  planes are needed by every refinement, but can be made 3.4 times faster:
  exp/vector_index-qplanes (fits this branch: merged on a scratch branch without
  conflict, unit checks of both pass).
- `tools/groups_ab.py` is untouched (exp/vector_index-relsample changes it):
  `tools/scan_ab.py` is a file of its own, so the two merge without conflict.

## Log (newest first)
2026-12-24 03:05 UTC: main 1cef9bb (relsample merged there) merged, conflicts resolved,
gates and checks again: ready at fa06951. 200k after the merge: 0.95 x1.20, 0.99 x1.09.
2026-12-24 01:50 UTC: main debe268 merged; both gates and clang pass at 6777557: ready.
Next experiment (its own branch): `bits_query` makes the query's planes one dimension
at a time in doubles, 15,600 cycles a query, which is 9% of a search at 60k rows and 2%
at 1M: the same in AVX2 (levels 4 doubles at a time, a plane's bits by movemask).
2026-12-24 00:30 UTC: `MINIDB_IVF_SCAN=ab` made fair (each scan its own slack); tables'
set-up with AVX2; the few-rows threshold tried and left; sanitizer, thread and valgrind
runs; main merged twice more.
2026-12-23 22:50 UTC: kernel, columns, tables and walk; unit checks; first numbers
(1M 0.95: 364 -> 268 us before the set-up was vectorized).
