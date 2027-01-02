# Proposal: input_wait light
Status: dropped
Checked at: - (nothing to merge; the commit on this branch is the experiment's two switches on main f5aecbb)
Switch: none kept (the experiment: MINIDB_INPUT_WAIT_US, MINIDB_INPUT_WAIT_MS); asks to become the default: no

## Idea
A block of statements that comes after the engine had nothing to do takes longer than
one that follows at once: 1.0-1.1 ms for a block of 10 exact searches (200k rows,
through tests/bench.py's Engine) right after another block, 1.6-1.8 ms after any pause
of 10 ms or more, whether the client slept or was busy. Every search benchmark is such
a block. One part of it is the main thread's wake-up: its virtual core has halted, the
host has taken the core's thread off the processor, and the first byte of input waits
0.25-0.3 ms for it (`SELECT 1;` from a client that writes and reads without threads:
0.05 ms right after another statement, 0.28-0.35 ms after a pause of 20 ms or more).

This experiment: the main thread does not sleep in read() but waits for input in steps
(ppoll with a timeout of 50 us) for a while after it began to wait. A core that is
woken that often is not taken off the processor (the host polls a halted core for
200 us before it gives it up), so the input finds the thread awake.

It is the cousin of exp/statements-awake (dropped: threads that spin for 50 ms), with a
sleeping wait instead of a spinning one, and for seconds instead of 50 ms.

Approaches considered:
1. **The main thread waits in steps (measured, below).**
2. **A thread on every core that wakes in steps** (so the cores of the workers and of
   the client stay awake too): measured, no better than 1 for the first statement, and
   the blocks get slower (the threads tick on while statements run in the prototype).
3. **Unusual: ask the kernel not to halt** (/dev/cpu_dma_latency, idle=poll): needs
   root and is a setting of the machine, not of a program; not tried.

## Results (2027-01-02, 2 cores, Intel Xeon 2.10 GHz (Sapphire Rapids), KVM guest, 200k rows)
What the wait costs (the engine waiting, nothing else running):

| Step asked for | Wake-ups a second | Processor time of the engine |
|---|---|---|
| none (asleep) | 0 | 0 |
| 1000 us | 900 | 1.0-1.2% of a core |
| 200 us | 3,500 | 4.3% |
| 50 us | 9,300 | 8% |

What it gains, a client without threads (one write, reads until all answers are there),
after a pause of 1 s in which client and engine slept; ms, medians of 7-9:

| Block | asleep | steps of 500 us | 200 us | 50 us | (right after another block) |
|---|---|---|---|---|---|
| `SELECT 1;` | 0.28-0.35 | 0.22 | 0.25 | 0.12-0.15 | 0.05 |
| 1 exact search | 0.46-0.64 | 0.44 | 0.46 | 0.36 | 0.19-0.22 |
| 10 exact searches | 1.09-1.20 | 0.98 | 1.08 | 0.86 | 0.66-0.73 |

Only the shortest step works: with 200 us the halts are longer than the host's polling.

Blocks of 10 exact searches through tests/bench.py's Engine (a writer thread, a reader
thread, a queue), medians of 8-10 blocks, ms:

| Before the block | asleep | steps of 50 us |
|---|---|---|
| client and engine slept 1 s | 2.0 | 1.67 |
| another process worked for 2 s, then the statements were built (as the harness does it) | 1.75, 1.73 | 1.87, 1.76 |

tests/bench.py itself, in turn (`tools/method_ab.py`), s, median (best):

| Benchmark | asleep | steps of 50 us | |
|---|---|---|---|
| truth cached (pauses of 4-40 ms, the client busy), 10 runs each: | | | |
| vec_exact | 0.0017 (0.0014) | 0.0014 (0.0012) | x1.21 |
| vec_index_query | 0.0070 (0.0065) | 0.0066 (0.0053) | x1.06 |
| vec_filter50 | 0.0036 (0.0032) | 0.0033 (0.0031) | x1.07 |
| vec_filter1 | 0.0057 (0.0054) | 0.0057 (0.0052) | x1.01 |
| keyword | 0.0171 (0.0145) | 0.0175 (0.0150) | x0.98 |
| hybrid | 0.0130 (0.0118) | 0.0148 (0.0118) | x0.88 |
| truth computed anew before every part, as in a scoring run (pauses of 0.3-15 s, another process busy), window 60 s, 6 runs each: | | | |
| vec_exact | 0.0019 (0.0014) | 0.0018 (0.0014) | x1.08 |
| vec_index_query | 0.0082 (0.0066) | 0.0087 (0.0073) | x0.94 |
| vec_filter50 | 0.0053 (0.0035) | 0.0060 (0.0038) | x0.88 |
| vec_filter1 | 0.0071 (0.0057) | 0.0079 (0.0073) | x0.90 |

Dropped: it helps where client and engine both slept, and after the short pauses of a
run with cached truth; where another process is busy until the block is written, as in a
scoring run, it gains nothing or loses, and it costs 8% of a core for as long as the
engine waits (up to a minute would be needed: the truth of one part takes 0.3 to 58 s).

Commands to repeat: `MINIDB_INPUT_WAIT_US=50 MINIDB_INPUT_WAIT_MS=60000 python3 tests/bench.py --only vec_exact,…`
against the same without the variables; for a scoring run's pauses delete
`/tmp/minidb-bench-data/truth_*.json` before every run.

## Tests
None (not proposed).

## Changes
`src/main.c`, `src/exec.c`: the two switches of the experiment. Not for merging.

## Risks and open points
- What the pause costs besides the main thread's wake-up, and what can be had without
  keeping cores awake, is in exp/worker_wake-apart: in the first block of a process the
  second statement thread woke behind the main thread on the same core (1 ms), and the
  first statement was run alone.
- Not looked at: why the blocks are slower with the steps after a long pause in which
  another process was busy (the core that ticks at 8% may be kept at a low clock
  frequency by the host; not measurable from inside the guest).

## Log (newest first)
2027-01-02 04:00 CET: measured, dropped.
