# Proposal: vector_index qplanes
Status: ready
Checked at: b481915 (merged with main at 1cef9bb)
Switch: MINIDB_IVF_QPLANES=plain (the planes one dimension at a time, as before); asks to become the default: yes (on this branch it is, where the processor has AVX2)

## Idea
Every search below recall 1 first turns the query into bit planes for the two short
codes (`src/ivf_bits.c` `bits_query`: 4 planes for the signs, 6 for the 3-bit codes).
`planes` does that one dimension at a time in doubles (a division, two conversions and
two sums each): 15,400 cycles a query at 384 dimensions on this machine, whatever the
size of the index. A search of 60,000 rows takes about 170,000 cycles in all, one of
200,000 rows 330,000: this fixed part is 9% and 5% of them (2% at 1M rows here; main's
machine searches 1M rows in 100 us, where it should be about 4%).

Approaches considered:

1. **The same arithmetic, 4 dimensions at a time (built).** AVX2: 4 doubles per step
   with the same division and additions, so the levels are those of the plain loop; a
   plane's word is one bit of each of 64 bytes, taken by two `movemask`s instead of
   eight multiplications. Only the order in which the sums over the dimensions (Σ q²,
   what rounding lost, the sum of the rounded numbers) add up differs, in their last
   bits as doubles.
2. **Floats, 8 or 16 dimensions at a time.** Twice as fast again, but a level changes
   wherever a number lies within 1e-7 of a boundary: other planes for about one query
   in a thousand, so answers that differ now and then. Not needed once 1 is at 4,500
   cycles.
3. **Unusual: keep the planes of the last queries.** A table of the last few query
   vectors (by hash) with their planes: the same vector searched again (another filter,
   the next page) costs nothing. Helps only repeated queries, and needs memory per
   thread. Not built.
4. **Make the 4-bit planes only when needed.** They are needed by every refinement
   (`bits_refine` reads both codes), so nearly always: nothing to gain.

Built: 1. `planes_avx2` next to `planes_plain` (the old function under a new name);
`planes` picks by the processor and the switch. `bits_query` itself is untouched.

## Results (2026-12-24, machine: 2 cores, Intel Xeon 2.80 GHz model 85 (Cascade Lake), bench data 384 dimensions)
`bits_query` alone (both sets of planes, 20,000 calls): 15,390 -> 4,470 cycles.

Searches, processes of both kinds in turn, 8 each, 400 queries, thread CPU time per
search (medians; 60,000 rows of the bench's 1M):

| Search | plain (main) | AVX2 | |
|---|---|---|---|
| target 0.95 | 74.5 us | 69.1 us | x1.08 |
| target 0.99 | 79.4 | 71.5 | x1.11 |
| target 0.95, cat < 50 | 62.8 | 58.6 | x1.07 |

The answers of all 1,200 searches are the same, byte for byte, in all 16 processes.

Again after main 1cef9bb was merged, on a machine that had become slower and less even
(the same code took 81 instead of 69 us): 60,000 rows x1.09, x1.06 and x1.22 (8
processes each); 200,000 rows, 6 processes each: 0.95 167.4 -> 162.1 us (x1.03), 0.99
176.3 -> 171.6 (x1.03); the same answers in all processes. What is saved is the same 4
us a search at every size (10,900 cycles at 2.8 GHz).

Command to repeat them: `python3 tools/qplanes_ab.py` (`--rows 200000` for more rows)

## Tests
At b481915 (main 1cef9bb merged, without conflict) the gates and clang; at 7cfd6d5 (main
debe268) the gates too and everything else below:
- `tools/gate.sh` passes with the default (AVX2) and with `MINIDB_IVF_QPLANES=plain`
  (full run 6388/6388, statements and row_write checks, checking build, the probes,
  sql_regress, quick checking run 1820/1820). At b481915 the plain run stopped once at
  main's file fuzzer, which fails the same way on main (see Risks); the steps after it
  were run again and passed.
- `CC=clang ./build.sh` ok (no gcc-12 here); `tools/warnings.sh src/ivf_bits.c`: none;
  `tools/macos.sh` ok; `tools/arm64.sh` 1820/1820 (no AVX2 there: the plain loop).
- `./build.sh unit`: all ok. `unittests/test_bits.c`, new: both ways give the same
  planes for 7 sizes from 64 to 4095 dimensions and 4 kinds of queries (numbers far
  beyond the cut-off, all zeros, a single number); step and sums equal to 1e-12 and 1e-9.
- `tools/probe_recall.py --rounds 30`, `ivf_rank` and `ivf_est`: the probe prints the
  same, line for line, with AVX2 and plain (`ivf_rank`: the 6 groups below target that
  main has, seeds 20, 23, 30; `ivf_est`: 0).
- Sanitizers where the planes are made (the tests' vectors are too short for codes):
  `probe_recall.py` on `minidb-check` (both methods) and a script of inserts, deletes
  and 420 searches on 30,000 rows × 384: no report.
- Merged with exp/vector_index-tables on a scratch branch: no conflict, builds, the
  unit checks of both and the quick run pass.

## Changes
- `src/ivf_bits.c`: `planes_plain` (renamed), `planes_avx2`, `planes` (choice),
  `bits_planes` (for tests); `src/ivf_bits.h`: its declaration.
- `unittests/test_bits.c`, `tools/qplanes_ab.py` (new).
- Nothing in the file format, `build.sh` or the core types.

## Risks and open points
- Not bit for bit the plain loop's numbers: the step and the two sums can differ in the
  last bits of a double (their floats, which is all a search uses, differ then about
  once in 1e8 queries), and a level where a number falls on a boundary to 16 digits.
  The planes were the same in every case tried.
- Main's file fuzzer finds a damaged file that keeps the engine busy for more than 60 s,
  on main 1cef9bb and on debe268 alike (so not from the proposals merged since), also
  on an idle machine: `python3 tools/fuzz_file.py --bin ./minidb-check --rounds 100
  --seed 79720` ("PROBLEM 79 fields timeout") and `--seed 82468` ("PROBLEM 97 fields
  timeout"). It stopped two of four gates here.
- Independent of exp/vector_index-tables (ready): that one changes the end of
  `bits_query` and adds functions further down; this one changes `planes` above it and
  the end of the header. Merged on a scratch branch: no conflict, builds, the unit
  checks of both and the quick run pass.

## Log (newest first)
2026-12-24 03:40 UTC: main 1cef9bb merged; gates both ways and clang at b481915: ready.
2026-12-24 02:30 UTC: gates both ways, compilers, portability checks, recall probes and
sanitizer runs pass at 7cfd6d5 (above). Main has moved (1cef9bb): next, merge it, the
gates again, then `ready`.
2026-12-24 01:55 UTC: built and measured.
