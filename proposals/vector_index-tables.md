# Proposal: vector_index tables
Status: in progress
Checked at: — (not ready yet)
Switch: MINIDB_IVF_SCAN=planes (the scan as it was) | ab (both, timed apart in one process); asks to become the default: yes (it is the default on this branch wherever the processor has AVX2 and FMA)

## Idea
The estimated searches (`ivf_rank`, `ivf_est`) read a list by scanning its rows' first
codes (one sign per dimension, `src/ivf_bits.h`): `bits_scan` takes, per row, a population
count for every 64-bit word and each of the query's 4 planes. On a processor without
AVX-512 VPOPCNTDQ (every AVX2 machine, and AVX-512 ones before Ice Lake) that is 75 cycles
a row at 384 dimensions, and with it 25 (main's own comment in `bits_scan`). It was the
largest single part of an approximate search here.

Approaches considered:

1. **Tables over columns (built here).** Keep a second copy of the first codes turned by
   90 degrees: per block of 64 rows one line of 64 bytes for every 8 dimensions (byte r =
   row r's signs of those 8 dimensions = two groups of 4). For a query, make per group of
   4 dimensions the 16 possible partial sums of q (rounded to 0…127 in a common step): a
   16-byte table that fits a register. One `vpshufb` then looks up a group's entry for 64
   rows at once (32 with AVX2); 2 lookups and 3 adds per line. Expected: far fewer cycles
   a row, and a closer estimate (the query is rounded to a 127th of a group's range, not
   to 4 bits a dimension). Costs: 60 bytes a row of memory, tables to make per query.
2. **Planes with a byte-wise population count.** Keep the layout, replace `popcnt` per
   word by the `vpshufb` nibble count over 8 rows at a time (AVX2 Harley-Seal style).
   No new memory. But it still makes 4 planes × 6 words of work a row: perhaps 2× better
   than now, not 10×, and the estimate stays as coarse.
3. **Unusual: no first codes at all for short lists.** Read the 3-bit second codes
   directly (128 bytes a row) with VNNI byte products where a list has few rows left
   after the annulus cut. Saves the scan, but reads twice the memory per row and its
   kernel is the slowest of the three per row; only pays where the first codes prune
   little. Not built.
4. (Variant of 1) 8 dimensions per table of 256 entries with gathers: slower than
   `vpshufb` by an order of magnitude on every x86 so far. Not built.

Built: 1. `bits_cols_make` turns a list's codes into columns (when the index is built,
or at a list's first search after its members changed, under the cache set's build lock
as the lists' int8 copies are). `bits_tables` makes the query's tables at its first list
(AVX2: 3,000 cycles at 384 dimensions). `bits_scan_cols` is the kernel (AVX-512BW: 64
rows an instruction; AVX2+FMA: 32; both give the same floats, checked in
`unittests/test_bits.c`). The walks (`src/ivf_walk.c`) use it where they scanned by
planes; a filter that keeps under a quarter of the rows never scanned (it tests the rows
first and reads both codes of those left) and still does not. The slack of a row's lower
bound takes the tables' own rounding (`tround`), which is much smaller than the planes'.

Micro-benchmark of the kernel alone (384 dimensions, lists of 500 rows, this machine):
planes 74.5 cycles a row, tables 6.0; rms error of the estimate against the sum with the
query itself: planes 0.00422, tables 0.00046.

## Results (2026-12-23, machine: 2 cores, Intel Xeon 2.80 GHz model 85 (Cascade Lake: AVX-512 BW/VNNI, no VPOPCNTDQ, no AMX), 1M × 384)
In one process (`MINIDB_IVF_SCAN=ab`, thread CPU time per search, medians of 3 processes,
400 queries each way). Preliminary: measured before the tables' set-up was vectorized
(it cost 26,000 cycles a query then, 3,000 now); to be repeated.

| Search (us) | planes (default on main) | tables |
|---|---|---|
| 1M, recall 0.95 | 364 | 268 (x1.36) |
| 1M, recall 0.99 | 445 | 336 (x1.32) |
| 1M, recall 0.95, cat < 50 | 468 | 364 (x1.28) |
| 1M, recall 0.95, cat < 10 (no scan either way) | 263 | 264 (x1.00) |
| 60k, recall 0.95 (after the set-up was vectorized; before: x0.92) | 92 | 86 (x1.08) |
| 60k, recall 0.99 | 98 | 92 (x1.06) |

Recall at 60k rows, 200 queries (share of the exact answers' rows found): 0.95: tables
0.982, planes 0.975; 0.99: 0.995 / 0.994; cat < 50: 0.999 / 0.999.

Command to repeat them: `python3 tools/scan_ab.py --recall` (and `--rows 60000`)

## Tests
So far: `unittests/test_bits.c` (new checks: tables against the exact sum, both kernels
against the scalar formula, rows kept and their order, 7 sizes) passes with the address
and undefined-behaviour sanitizers; quick run 1820/1820 with the fast build.
Still to do: full gate with the default and with `MINIDB_IVF_SCAN=planes`, checking
build, threads build (the columns made at a first search), clang, `tools/probe_recall.py`
both ways, bench recall, `tools/warnings.sh`, `tools/arm64.sh` (no kernel there: planes).

## Changes
- `src/ivf_bits.c/.h`: columns (`bits_cols_*`), tables (`bits_tables`), kernels
  (`bits_scan_cols`), BitQuery fields `q`, `tab`, `tstep`, `tzero`, `tround`.
- `src/ivf_int.h`, `src/ivf_lists.c`: `IvfList.cols` (+ own memory when a list grew),
  `Ivf.cols_block`, made in `fill_run`, dropped where `cok` is; `ivf_scan_mode`.
- `src/ivf_walk.c`: both walks scan by tables where the processor has the kernel.
- `src/vindex.c`, `src/ivf_search.c`: `MINIDB_IVF_SCAN=ab` for timing (as `MINIDB_IVF_GROUPS=ab`).
- `tools/scan_ab.py` (new), `unittests/test_bits.c`.
- Nothing in the file format (the columns are made from the codes in memory), `build.sh`
  or the core types.

## Risks and open points
- Memory: +60 bytes a row at 384 dimensions (48 of signs, 12 of numbers) next to the
  64 bytes of first codes, which stay (the few-rows path and the refinement read them by
  row): +60 MB at 1M rows, 4% of the vectors' size. With `MINIDB_IVF_SCAN=planes` none.
- Only measured on a processor without VPOPCNTDQ. With it (main's machine) the planes
  take 25 cycles a row by main's comment, so a gain is expected there too, but smaller:
  measure with `tools/scan_ab.py`.
- The answers differ a little from the planes' (other rounding of the estimates): recall
  has to be checked again, not assumed.
- `tools/groups_ab.py` is untouched (the relsample branch changes it): `tools/scan_ab.py`
  is a file of its own, so the two proposals merge without conflict.
- `bits_query` itself takes 15,600 cycles a query (5.6 us of a 90–260 us search): its
  planes are still needed for the second codes and the few-rows path. An idea for later:
  make the 4-bit planes only when a list is scanned by planes.

## Log (newest first)
2026-12-23 23:20 UTC: kernel, columns, tables and walk done; unit checks pass; first
numbers above. Next: repeat the A/B at 1M and 200k with `tools/scan_ab.py --recall`,
recall probes, the gates both ways, then `ready`.
