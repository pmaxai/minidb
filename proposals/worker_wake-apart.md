# Proposal: worker_wake apart
Status: in progress
Checked at: - (on main f5aecbb)
Switch: MINIDB_WORKER_WAKE=apart; asks to become the default: not yet (numbers below are first ones)

## Idea
Every search benchmark is one block of statements that arrives after the engine has had
nothing to do (the harness computes the truth and builds the statements first). What that
first block pays beyond a block that follows at once was measured part by part
(2027-01-02, 200k rows, block of 10 exact searches through tests/bench.py's Engine):
a block right after another takes 1.0-1.1 ms, after any pause of 10 ms or more
1.6-1.8 ms, and the first block of a process after its load 1.8-2.4 ms.

Where the first block of a process loses it (marks in the engine, 14 fresh processes,
1 s pause after the load): in 14 of 14 the second statement thread either ran no
statement at all (5) or began 0.85-1.5 ms after the run began, on the core the main
thread was on (9). The block ran on one core. Why: the kernel wakes a thread on the core
it ran on last, or on the waker's, unless it sees an idle one, and a virtual core that
has halted (its host thread off the processor) does not count as idle
(`available_idle_cpu()` is false for a preempted vCPU). The worker was made while the
main thread ran, so on the other core; after the pause the client's write wakes the main
thread on that same core; the worker is then queued behind the main thread until its
time slice ends, and the other core sleeps on. In later blocks it is rarer (2 of 50
blocks), because the two threads last ran on different cores.

**This method:** before the main thread hands out the first statement of a run that
follows a wait for input, it sends every sleeping worker to a core of its own, none to
its own core (`pthread_setaffinity_np` with one core; the first 15 workers). The worker
takes all cores back as soon as it runs, so the affinity only decides where it wakes.
Cost: two system calls for each worker in a block that follows a wait.

Approaches considered:
1. **Wake the workers apart (this).**
2. **Keep the cores awake: the main thread waits for input in steps of 50 us** (so its
   virtual core never halts for long). Measured with a prototype, see "Other things
   measured": it gains 0.3 ms a block when client and engine both slept, nothing or a
   loss when the client was busy until it wrote (as the harness is), and costs 8% of a
   core while waiting. Not built.
3. **Unusual: no second thread at all for short blocks** (the main thread alone runs a
   block of 10 in 1.1 ms of processor time; side by side it is 0.6 ms plus the
   wake-up). Not tried: larger blocks need the second core, and the engine cannot know
   the block's length when it begins.

## Results (2027-01-02, 2 cores, Intel Xeon 2.10 GHz (Sapphire Rapids), KVM guest, 200k rows)
First numbers, to be replaced by the A/B runs in progress.

First block of 10 exact searches of a fresh process (load, pause, block; tests/bench.py's
Engine; median of 7 processes, two rounds), ms:

| Pause after the load | kernel | apart |
|---|---|---|
| none (statements built: 4 ms) | 1.78, 1.91 | 1.55, 1.71 |
| 0.03 s | 1.79, 1.76 | 1.82, 2.14 |
| 0.3 s | 2.03, 2.12 | 1.80, 1.84 |
| 1.5 s | 2.03, 2.28 | 1.85, 1.90 |

With the engine's marks (8 fresh processes each, 1 s pause): kernel 5 of 8 on one core;
apart 8 of 8 on two cores, the worker's first statement 110-210 us after the run began.

## Tests
Not run yet.

## Changes
`src/pipeline.c` (wake_apart, two flags per worker, the worker gives the affinity back),
`src/methods.c` (area worker_wake: kernel, apart).

## Risks and open points
- Linux only (other systems: the method does nothing).
- A worker is bound to one core from the wake-up call until it runs. If that core is
  busy with another program, it waits there until the kernel's balancer would have moved
  it; it cannot be moved before it has run once.
- The first statement of a process's first block is still run alone by the main thread
  (pipeline_look times one candidate before the first run): about 0.3 ms in which the
  second core does nothing. Next step to measure.

## Other things measured
(to be filled in: the waiting in steps, the parts of the pause)

## Log (newest first)
2027-01-02 03:10 CET: method built, first numbers. Next: bench A/B with cached truth and
with the truth computed anew (as a scoring run), tests, then the first statement of the
first run.
