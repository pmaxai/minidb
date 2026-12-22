# Proposal: statements parallel
Status: ready
Checked at: 7e2eeed (merged with main at 7620f71; the commit after it changes only this file)
Switch: MINIDB_STATEMENTS=parallel (default in main since 684189e); asks to become the default: it is

**What is new since the decision.** Main reviewed this branch at 3cd9d78,
merged it at c61e47f as the new default (684189e) and wrote it up in
EXPERIMENTS.md ("statements: waiting SELECTs on all cores"). This is a
second, small proposal on the same branch: one change that was pushed
after the commit reviewed (7964a52), now merged with the current main.
The whole difference to main is 12 lines of src/pipeline.c (and this
file): `git diff origin/main...origin/exp/statements-parallel -- src`.

## Idea
In a run of waiting SELECTs the main thread runs statements too, on a
reader session of its own, whenever it has none to hand out. That is right
on few cores: after a pause the other threads take 0.05-1.6 ms to wake,
and the main thread is half of the threads on 2 cores. On many cores it
is the only thread that hands statements out: while it runs a statement
that takes much longer than the others, the window of statements in
flight (8 per thread) runs empty and the workers sleep. So with 7 or more
workers (`HELP_BELOW`; 8 threads or more) the main thread only hands out
and waits for half of the window to be answered before it fills it again,
as it did before it ran statements itself (that version, c5dfc28,
measured on 2 cores at 18:15 UTC: 1M batches x1.54-2.39).

## Results (2026-12-22, 2 cores, Intel(R) Xeon(R) Processor @ 2.30GHz)
No numbers for the change itself: this machine has 2 cores, where nothing
changes (1 worker: the main thread still runs statements). With
MINIDB_THREADS=9 on 2 cores the path is taken, and only its correctness
can be seen. The premise (workers running dry behind a long statement of
the main thread) is by reasoning, not by measurement: on a machine with 8
or more cores, `python3 tools/statements_bench.py --n 1000000` with
HELP_BELOW at 7 and at 1000 would show it.

| Benchmark | current default | this method |
|---|---|---|
| any, on 2-7 cores | unchanged | unchanged |
| 8 cores and more | not measured | not measured |

## Tests
At 7e2eeed: `tools/gate.sh` ok with the method on, off
(MINIDB_STATEMENTS=serial) and with every pair of waiting SELECTs side by
side on 9 threads (MINIDB_THREADS=9 MINIDB_STATEMENTS_MIN_US=0). One
merge of main earlier (dfa1607): the forced gate on 2 threads ok;
statements_stress.py 20 seeds with MINIDB_THREADS=9, statements_diff.py
448 scripts with MINIDB_THREADS=24: 0 differ; thread sanitizer (built
outside build.sh with -Wno-error=maybe-uninitialized): 6 stress seeds
with MINIDB_THREADS=9 and 4 with 2 threads: 0 reports; `CC=clang
./build.sh` passes. gcc 12 is not installed here: not checked.

## Changes
src/pipeline.c: HELP_BELOW, `helps` in pipeline_run (the main thread
takes a statement only when it helps; the wait for room in a full window
is for half of it when it does not). Nothing else.

## Risks and open points
- Not measured where it matters (8 cores and more). If the organizer's
  machine has that many, the choice of 7 is a guess; on 2-7 cores it
  changes nothing.
- Dropped here, because main solved it its own way after the merge
  (731a263, threads_shared): a thread that holds a cache set's build lock
  fanning out inside a run (the range benchmark's column copy was made by
  one thread while the other waited: 0.028 -> 0.048 s as timed by the
  bench; with the fan-out 0.032 against 0.032 serial).

## Log (newest first)
2026-12-22 23:05 UTC: main merged the branch as the new default (684189e, reviewed at
3cd9d78). This file rewritten for what is left: the 7964a52 change, merged
with main 7620f71. The full proposal as reviewed is in git at c61e47f
(proposals/statements-parallel.md) and in EXPERIMENTS.md.
2026-12-22 22:12 UTC: with 7 or more workers the main thread only hands
out (7964a52); MINIDB_THREADS=9 and 24 pass the tools.
2026-12-22 15:10-21:35 UTC: the method built, tested and proposed (see
c61e47f).
