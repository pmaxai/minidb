# Proposal: worker_wake apart
Status: ready
Checked at: ae543bb (merged with main at f5aecbb: the branch starts there, and it is still main's head; the commits after ae543bb add `--fresh-truth` to tools/method_ab.py and this file)
Switch: MINIDB_WORKER_WAKE=early (or =apart); asks to become the default: yes, early

## Idea
Every search benchmark is one block of statements that arrives after the engine has had
nothing to do: the harness computes the truth and builds the statements first. For
vec_exact, vec1m_scan and keyword it is also the first block of its process. Such a
block takes much longer than the same block sent again at once (200k rows, 10 exact
searches through tests/bench.py's Engine: 1.0-1.1 ms right after another block,
1.6-1.8 ms after any pause of 10 ms or more, 2.0-2.3 ms as the first block of a process
0.3 s or more after its load; vec_exact in a run that computes the truth anew: 2.6-3.2 ms,
with cached truth 1.4-1.7 ms).

Where the first block of a process loses it, from marks in the engine (a build with
timestamps, 14 fresh processes, 1 s pause after the load): in 14 of 14 the second
statement thread ran no statement at all (5) or began its first one 0.85-1.5 ms after
the run began, on the core the main thread was on (9). The block ran on one core. At 1M
rows the two threads shared one core for several ms (the statements split evenly, the
block took 9.7 ms instead of 8.2).

Why: the kernel wakes a thread on the core it ran on last, or on the waker's, unless it
sees an idle one; and a virtual core that has halted, with its host thread off the
processor, does not count as idle (`available_idle_cpu()` is false for a preempted
vCPU). The worker is made while the main thread works, so on the other core. After the
pause the client's write wakes the main thread on that core; the worker is then queued
behind it until the main thread's time slice ends, and the other core sleeps on. In
later blocks it is rarer (2 of 50 blocks after pauses), because the two threads last ran
on different cores. In a test program outside the engine (one thread wakes another after
a pause and works on) it happened once in 150 wake-ups, and cost 3.4 ms.

Two methods, the second contains the first:

- **apart:** before the main thread hands out the first statement of a run that follows
  a wait for input, it sends every sleeping worker to a core of its own, none to its own
  core (`pthread_setaffinity_np` with one core; at most 15 workers, and no more than
  there are other cores). A worker takes all the process's cores back as soon as it
  runs, so the affinity only decides where it wakes. Cost: two system calls for each
  worker, in a block that follows a wait.
- **early:** apart, and the first SELECTs of a process that wait together start a run at
  once when the statement threads are there already (they are made when the program
  waits for input after 5 ms of work). Until now the first one was timed alone by the
  main thread before any run (pipeline_look), and it is the slowest statement of the
  process (0.25-0.4 ms at 200k rows), with the other core doing nothing. The run judges
  the statements itself, as every run does after 16 of them.

Approaches considered:
1. **Wake the workers apart, and the first run at once (this).**
2. **Keep the main thread's core awake** (wait for input in steps of 50 us): built as a
   prototype and dropped, exp/input_wait-light: nothing or a loss where another process
   is busy until the block comes, and 8% of a core while waiting.
3. **Wake the workers when input arrives, before the statements are looked at:** the
   hand-out follows the read by 10-50 us; nothing to win except in the first block, which
   early covers.
4. **Unusual: bind the threads to their cores for good** (main on one, each worker on
   its own): no wake-up can go wrong, but the kernel could no longer move them away from
   a core another program needs; not tried for that reason.

## Results (2027-01-02, 2 cores, Intel Xeon 2.10 GHz (Sapphire Rapids), KVM guest)
First block of a fresh process, 1.5 s after its load, the methods in turn, one process
for each measurement (`python3 tools/worker_wake_ab.py`; ms, median and quartiles; last
column: from the engine's trace, how many statements of the first run the main thread ran
itself):

| | kernel (default) | apart | early |
|---|---|---|---|
| 200k rows, 10 exact searches (vec_exact), 18 processes each | 1.96 (1.85-2.13); 8 of 9 | 1.83 (1.60-2.04); 5 of 9 | 1.67 (1.51-1.95); 5 of 10 |
| the same, 24 each | 2.15 (1.96-2.40) | | 1.76 (1.57-1.86) |
| the same, 12 each, an hour and a half later | 2.22 (2.15-2.96); 7.5 of 9 | 2.07 (1.89-2.39); 5 of 9 | 1.80 (1.73-1.95); 5.5 of 10 |
| 1M rows, 50 exact searches (vec1m_scan), 9 each | 9.66 (9.13-11.40) | 8.24 (7.84-8.41) | 8.17 (7.55-9.57) |
| the block after it (200k; 1M) | 1.29; 7.31 | 1.24; 7.09 | 1.46; 7.05 |

kernel / early: x1.17, x1.22 and x1.23 at 200k, x1.18 at 1M.

tests/bench.py with the truth computed anew before every part, as a run on unseen data
does (`python3 tools/method_ab.py worker_wake kernel early -n 16 --only vec_exact
--fresh-truth`), s, median (best):

| Benchmark | kernel | apart | early | |
|---|---|---|---|---|
| vec_exact, 16 runs each | 0.0027 (0.0016) | | 0.0017 (0.0014) | x1.62 |
| vec_exact, 14 each | 0.0026 (0.0015) | | 0.0016 (0.0012) | x1.55 |
| vec_exact, 14 each | 0.0027 (0.0017) | 0.0020 (0.0014) | | x1.32 |
| vec_exact, 14 each | | 0.0019 (0.0015) | 0.0021 (0.0013) | x0.90 |
| vec_exact, an hour and a half later, 16 each | 0.0019 (0.0014) | | 0.0017 (0.0013) | x1.09 |
| vec_exact, then, 20 each | 0.0022 (0.0014) | | 0.0018 (0.0012) | x1.22 |
| vec_exact, then, 12 each | 0.0020 (0.0013) | 0.0016 (0.0015) | | x1.25 |
| keyword, 10 each | 0.0161 (0.0142) | | 0.0149 (0.0137) | x1.08 |
| hybrid, 10 each | 0.0139 (0.0131) | | 0.0138 (0.0129) | x1.01 |
| vec_index_query, 8 each | 0.0082 (0.0062) | 0.0076 (0.0060) | | x1.07 |
| vec_filter50, 8 each | 0.0042 (0.0038) | 0.0040 (0.0033) | | x1.02 |
| vec_filter1, 8 each | 0.0072 (0.0060) | 0.0072 (0.0056) | | x1.01 |

With cached truth (`tools/method_ab.py worker_wake kernel early -n 10`), median (best):

| Benchmark | kernel | early | |
|---|---|---|---|
| vec_exact | 0.0017 (0.0015) | 0.0015 (0.0013) | x1.13 |
| vec_index_build | 0.0325 (0.0313) | 0.0333 (0.0300) | x0.98 |
| vec_index_query | 0.0078 (0.0061) | 0.0069 (0.0063) | x1.13 |
| vec_filter50 | 0.0033 (0.0030) | 0.0036 (0.0032) | x0.93 |
| vec_filter1 | 0.0066 (0.0049) | 0.0065 (0.0051) | x1.02 |
| keyword | 0.0171 (0.0145) | 0.0159 (0.0144) | x1.07 |
| hybrid | 0.0138 (0.0120) | 0.0138 (0.0123) | x1.00 |
| load_rows | 0.3615 (0.3410) | 0.3729 (0.3442) | x0.97 |
| pk_lookup | 0.2544 (0.2120) | 0.2557 (0.2189) | x0.99 |
| index_lookup | 0.5634 (0.5327) | 0.5648 (0.5201) | x1.00 |
| range | 0.0302 (0.0239) | 0.0256 (0.0222) | x1.18 |
| join3 | 0.0077 (0.0064) | 0.0076 (0.0063) | x1.02 |
| group_by | 0.0616 (0.0530) | 0.0585 (0.0494) | x1.05 |

What to take from it: the first search block of a process (vec_exact, vec1m_scan,
keyword) gains; the later blocks and everything else are within this machine's noise
(5-15% between medians of 10 runs; only the pairs in one row compare). How much
vec_exact gains in the harness changes from hour to hour, x1.1 to x1.6, with how often
the default's worker wakes behind the main thread (its median was 2.6-2.7 ms in the first
rows and 1.9-2.2 ms in the later ones); the first-block tool is steadier. With cached truth
the gain on vec_exact is smaller because the worker is only made when that block has
already arrived, so it wakes where the kernel puts a new thread.

Warm blocks after pauses (one process, a block of 10 after each pause, ms; kernel, then
apart, two rounds): no pause 1.05, 1.40 / 1.07, 0.94; sleep 0.05 s 1.98, 1.71 / 1.57,
1.58; sleep 1 s 1.79, 1.80 / 1.68, 1.83; client busy 1 s 1.84, 1.77 / 1.72, 1.61.
Nothing lost, perhaps 0.1 ms gained.

## Tests
At ae543bb, gcc 13.3:
- The steps of `tools/gate.sh` with the default (kernel): full run 6388/6388,
  statements_diff, row_write_same, statements_ahead, statements_batches, checking build,
  unit tests (22), sql_regress, cold_probes, races, few_rows, checking quick run
  1820/1820: ok. gate_probes (with the two new lines): ok except two probes that fail the
  same way with main's own build (f5aecbb) and the same seed:
  `probe_end_rows.py --rounds 15 --big --seed 860193` (3 differ) and
  `probe_one_value.py --rounds 60 --seed 860193` (1 differs).
- The same steps with `MINIDB_WORKER_WAKE=early` in the environment: `gate: ok`, no probe
  failed (another seed: the clock's).
- `MINIDB_WORKER_WAKE=apart`: full run 6388/6388, checking quick run 1820/1820,
  statements_diff 2766 scripts 0 differ, statements_batches ok.
- early: statements_stress 6 seeds 0 differ; with the thread sanitizer build 2 seeds
  0 differ and no report.
- `tools/probe_worker_wake.py`: seeds 1, 3 and 5 (the last with the clang build), with
  MINIDB_THREADS=4 and 8, with the checking build (in the gate) and the thread sanitizer
  build (2 and 4 threads): 0 problems. With the line that gives the affinity back taken
  out it reports 2.
- `CC=clang ./build.sh` (clang 18): ok, quick run 1820/1820 with early. gcc-12 is not
  installed. `tools/warnings.sh` and `tools/macos.sh` on the two sources, `tools/arm64.sh`:
  ok.

## Changes
- `src/pipeline.c`: wake_apart; two flags for each worker; the worker gives the affinity
  back; pipeline_look starts the first run at once (early); a third line of
  MINIDB_STATEMENTS_TRACE ("the main thread ran N of them itself, M of the first run's
  K"; it begins with "minidb: statements parallel:" like the first, so the tools that
  read the trace skip it).
- `src/methods.c`: area worker_wake: kernel (first, the default), apart, early.
- `tools/probe_worker_wake.py` (new, two lines in `tools/gate_probes.sh`): the three
  methods with all cores and bound to single cores (taskset) answer what
  MINIDB_STATEMENTS=serial answers, and after a last long block no thread is bound to a
  core. It fails when the line that gives the affinity back is taken out (tried).
- `tools/worker_wake_ab.py` (new): the first-block comparison above.
- `tools/method_ab.py`: `--fresh-truth`.
Nothing in the file format, `build.sh`, `tests/` or the core types. To make early the
default: move its row to the front of the area in `src/methods.c`.

## Risks and open points
- Linux only; elsewhere apart does nothing and early only starts the first run at once.
  `sched_getcpu`, `sched_getaffinity` and `pthread_setaffinity_np` are glibc's, not
  POSIX; they are behind `#ifdef __linux__`, as `F_SETPIPE_SZ` in reader.c and
  `RUSAGE_THREAD` in this file are behind theirs.
- Seen on this kind of machine (2 virtual cores under KVM). On real cores the kernel
  sees the idle core, so apart changes nothing there but the two system calls; with many
  cores it could not be tried here (with MINIDB_THREADS=4 and 8 on 2 cores the probe
  passes: at most one worker is sent to each other core, the rest wake as before).
- A worker is bound to one core from the wake-up call until it gets a statement. If that
  core is busy with another program it waits there; the kernel cannot move it before it
  has run once. A worker that is sent and gets no statement stays bound while it sleeps.
- The affinity a worker takes back is the main thread's at the time of the call, so a
  `taskset -p` on the running process is followed from the next block on.
- early: the first 16 to 32 SELECTs of a process go through a run even when they are
  light (one time, about 0.1 ms; pk_lookup shows nothing).
- What a pause still costs after this (200k, block of 10, after 1 s): the input is read
  0.45-0.75 ms after the client began to send instead of 0.26-0.38 ms (the client's
  writer thread and the main thread's wake-up), and the worker's first statement begins
  0.11-0.21 ms after the run (its core wakes from a halt) instead of 0.03-0.05 ms.

## Ideas for main, found on the way
- With cached truth the statement threads are made when the first block has already
  arrived: `idle()` in `src/main.c` calls `db_idle` (which waits up to 100 ms for idle
  work and returns as soon as input comes) before `pipeline_idle` (which starts the
  threads: a 16 MB stack, clone, a reader session; 0.14 ms of processor time in the first
  block). The other order would take it out of the block. It does not matter in a run
  that computes the truth (the threads are made during the pause).
- Numbers for search benchmarks taken with cached truth leave out what a pause costs:
  `--fresh-truth` of `tools/method_ab.py`, or `rm /tmp/minidb-bench-data/truth_*.json`
  before `tests/bench.py`.

## Log (newest first)
2027-01-02 05:31 CET: the three branches that wait for a decision (exp/list_codes-centred,
exp/vector_parse-blocks at 1142e46, this one) merged onto main f5aecbb in both orders:
no conflict; that tree builds, quick run 1820/1820, full run 6388/6388 with
MINIDB_LIST_CODES=centred and MINIDB_WORKER_WAKE=early, the three probes 0 differ.
2027-01-02 05:28 CET: gate with kernel and with early, apart's runs, clang, sanitizers:
ready. Nothing is open on this branch; what a pause still costs is under "Risks".
2027-01-02 04:18 CET: method early, probe, A/B tool, numbers; the gate runs with kernel
and then with early.
2027-01-02 03:10 CET: method apart built, first numbers.
