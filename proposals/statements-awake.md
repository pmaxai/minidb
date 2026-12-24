# Proposal: statements awake
Status: dropped
Checked at: - (nothing to merge; the commit on this branch is the experiment's switches on main bd282b1)
Switch: none kept (the experiment: MINIDB_SPIN_WORKER_US, MINIDB_SPIN_MAIN_US); asks to become the default: no

## Idea
In the timeline of exp/embed_queries-together the pipeline's second thread began its
first statement of a block 0.7 ms (this machine) to 2.7 ms (the machine before) after
the main thread: it sleeps on a condition variable between blocks, and its processor
sleeps with it. A block of 50 searches takes 3 to 6 ms, so a thread that comes a
millisecond late would be a fifth of it. If the threads stayed awake between blocks
(the worker spinning for new statements, the main thread polling its input instead of
waiting in read), every block of the search benchmarks could begin on both cores.

Approaches considered:
1. **Threads that spin between blocks (measured as an upper bound, below).**
2. **The worker woken before the run is set up** (a poke as soon as input arrives, so
   its wake-up overlaps the hand-out): at most the 0.1-0.3 ms of the hand-out; not
   built after 1 showed nothing to win.
3. **Unusual: no second thread for the first statements** (the main thread alone until
   the worker reports for work): what the pipeline does already; the worker joins when
   it is awake.

## Results (2026-12-24 23:50 UTC, 2 cores, Intel Xeon 2.10 GHz with AVX-512 and AMX, KVM guest)
Upper bound: main bd282b1 with two switches, threads that spin for 50 ms after their
last work (the harness needs about 10 ms to write the next block's 50 vectors as text).
`tests/bench.py --only …` five times each in turn, times from its CSV; median (best) s:

| Benchmark | as main | worker spins | worker and main thread spin |
|---|---|---|---|
| vec_index_query | 0.0059 (0.0053) | 0.0058 (0.0055) | 0.0078 (0.0057) |
| vec_filter50 | 0.0029 (0.0026) | 0.0025 (0.0025) | 0.0032 (0.0025) |
| vec_filter1 | 0.0041 (0.0033) | 0.0035 (0.0032) | 0.0039 (0.0033) |
| keyword | 0.0164 (0.0135) | 0.0187 (0.0146) | 0.0172 (0.0167) |
| hybrid | 0.0128 (0.0112) | 0.0129 (0.0107) | 0.0126 (0.0102) |
| vec_index_build | 0.0372 (0.0322) | 0.0458 (0.0451) | 0.0516 (0.0421) |

Nothing beyond the noise where it could help, and the index build, which wants both
cores for itself, is a quarter slower next to a spinning thread. The same would hold for
the client, which shares the two cores.

## Tests
None (not proposed).

## Changes
`src/pipeline.c`, `src/main.c`: the two switches of the experiment. Not for merging.

## Risks and open points
- Why the late thread costs nothing visible: the main thread runs statements itself
  from the first moment, the worker takes the next one when it is awake, and the
  client's own work (reading 50 answers, a queue between two Python threads) fills the
  same milliseconds.

## Log (newest first)
2026-12-24 23:55 UTC: measured, dropped.
