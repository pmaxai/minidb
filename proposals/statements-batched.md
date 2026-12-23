# Proposal: statements batched
Status: in progress
Checked at: - (branch started from main at 0d18dae)
Switch: MINIDB_STATEMENTS=batched (new) | ahead (the default of main) | parallel | serial; asks to become the default: not decided yet

## Idea
Area statements, the part nobody had measured: what a run of waiting
SELECTs costs outside the statements themselves. A client that sends 50
searches at once (tests/bench.py does, as every client that does not wait
for answers) is itself a program on the same two cores: every answer line
written wakes it (in the benchmark harness two threads: one reads the
line, one parses it), and it wakes on one of the cores a statement is
running on. Likewise its writer wakes every time the engine has taken
64 KB out of the pipe.

Measured before anything was built (2026-12-23 10:00-10:40 CET, 2 cores
Xeon 2.10 GHz, 1M x 384 bench data, recall target 0.95, blocks of 50
searches, each query once):
- the engine alone, input from a file, answers to /dev/null: 140 us a
  search on one thread, 80 us a search wall on two (4.0 ms a block);
- the same blocks through the harness (bench.Engine): 5.1-5.5 ms when one
  block follows the other at once, 6.2-6.7 ms after 2-50 ms without work,
  7.5-7.9 ms after 0.3 s (the bench always pauses before a measured part);
- an event log of a block (scratch build): both threads run statements
  nearly all the time, but a statement takes 160-200 us there instead of
  140, each thread loses 0.2 ms now and then to the client, and the main
  thread's read of the next 64 KB takes 90 us;
- scratch build, answers kept until the run ends: 6.3 -> 5.1 ms a block;
  the pipe widened to 1 MB at the start: 6.3 -> 5.5; both: 5.0 (medians of
  30 blocks, three rounds, alternating).
- tests/bench.py with that scratch build, 4 runs each, alternating: 13 of
  17 vector benchmarks faster (x1.1-1.6 at the console's 1 ms steps),
  range x1.15, hybrid x1.09, but keyword 15.0 -> 17.5 ms: 200 short
  answers kept to the end leave the client 2.5 ms of parsing after the
  engine has finished (as "output: answers in batches" found in 2026-12-20
  for the serial engine). So: batches, not everything at the end.

Three approaches to the cost of talking to the client during a run:
- (A) **answers in batches**: the answers of a run wait in the output
  buffer and are written together, at most a number of them or for a
  short time, and always when the run ends or the engine would wait for
  the client; the input pipe is widened as soon as the client is seen to
  send faster than the engine reads. Strengths: small, inside
  pipeline.c/reader.c; the client's work comes in few pieces. Weaknesses:
  an answer can wait a little for others; the right batch depends on the
  client.
- (B) a thread of its own for the pipes (reads and splits the input,
  writes the answers), so that no statement thread ever sits in read() or
  write(). Strengths: the main thread only runs statements. Weaknesses: a
  third thread on two cores, one more handing over per statement; the
  client is woken as often as before.
- (C, unusual) **answers only when a core is free for the client**: the
  engine counts its own running statements; while all cores run
  statements an answer waits, and it is written the moment a thread has
  nothing to do (then the client parses on a core that is idle anyway).
  Strengths: no time or count to tune; nothing waits when the engine is
  not using the machine. Weaknesses: with statements that wait for each
  other (keyword searches run only 1.4x faster on two threads) a core is
  "taken" but idle.
Building A first (with C's rule as one of the conditions to write).

## Results (date, machine: nproc and CPU model, data size)
Not measured yet with the method built; see "Idea" for the scratch build.

## Tests
None yet.

## Changes
None yet.

## Risks and open points
- A client that waits for an answer before it sends more must never wait
  for a held answer: answers are written before the engine waits for input.
- A quick answer followed by slow statements: how long may it wait?
  (The serial engine already holds lines of quick statements for one
  statement, at most about 300 us: output.c.)
- Keyword searches side by side wait for each other ("runs ended for
  waiting on each other" in MINIDB_STATEMENTS_TRACE); which lock is not
  known yet.

## Log (newest first)
2026-12-23 10:45 CET: branch and this file. Measurements above made with
scratch scripts (blocks through bench.Engine, an event log in a scratch
build). Next: method `batched` in pipeline.c (answers in batches, wide
input), tools/statements_blocks.py to measure blocks, then the batch
size and time by measurement.
