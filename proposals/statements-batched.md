# Proposal: statements batched
Status: ready
Checked at: 751504b (merged with main at ee60b3e; the commits after it change only this file)
Switch: MINIDB_STATEMENTS=batched (new; the default on this branch) | ahead (the default of main) | parallel | serial; asks to become the default: yes

## Idea
Area statements, the part nobody had measured: what a run of waiting
SELECTs costs outside the statements themselves. A client that sends 50
searches at once (tests/bench.py does, as every client that does not wait
for answers) is itself a program on the same two cores. Every answer line
handed to the system wakes it (in the benchmark harness two threads: one
reads the line, one parses it), and it wakes on a core that a statement is
running on: as a rule on the writer's, because the client has waited and
the writer has not. The methods parallel and ahead write every answer by
itself, with the lock held that every thread needs when its statement
ends.

`batched` is `ahead` plus this (src/pipeline.c, "method batched"):
- The answers of a run wait in a buffer and are handed over together: one
  more answer for every 4 us a statement of the run takes (4 to 64:
  MINIDB_STATEMENTS_BATCH), or after 4 ms (MINIDB_STATEMENTS_BATCH_US;
  looked at when a statement ends). What the client reads after the engine
  is done is work it could have done meanwhile, so quick statements get
  small batches: at some microseconds of the client's time an answer, a
  batch costs it about what two statements cost the engine.
- Nothing waits when it should not: answers go out at once when no
  statement waits to be begun (a core is free for the client, or will be:
  approach C below), when the last waiting statement is taken, when the
  run's statements take 4 ms or more themselves, and before the main
  thread waits for input or for answers. A client that waits for its
  answers before it sends more never waits for a held one.
- One thread at a time writes, without the lock: the others go on with
  their statements while the writer is pushed off its core by the client.
  (Seen in the event log of the first version: a write of 13 answers took
  200 us, and the other thread stood at the lock for 150 us of them.)
  Answers stay in input order; with more than 4 MB waiting, the next
  thread waits for the writer (a client that does not read).
- The input pipe is widened to 1 MB (reader_widen, as method ahead does
  for long INSERTs) at the first read that comes back full: the client's
  writer is done at once instead of waking for every 64 KB.
Statements that are not run side by side (too short, not SELECTs) are
untouched, and so are `ahead`, `parallel` and `serial`.

Where the time of a block of 50 searches goes (1M x 384, recall 0.95, 2
cores; measured before building anything, 10:00-10:40 CET):
- the engine alone, input from a file: 140 us a search on one thread, 80 us
  wall on two: 4.0 ms a block (each query once; the same 50 again: 3.0);
- through the harness (bench.Engine): 5.1-5.5 ms when one block follows
  the other at once, 6.2-6.7 after 2-50 ms without work, 7.5-7.9 after
  0.3 s. The bench always pauses before a measured part.
- an event log of such blocks (scratch build, clock_gettime at reads, job
  starts and ends, writes): both threads run statements nearly all the
  time, but a statement takes 160-200 us there against 137 in the engine
  alone (every phase of a search is 15-40% slower: parse 13 -> 17 us,
  centroid pass 23 -> 32, lists 69 -> 79, exact rows 16 -> 18), the first
  two statements of each thread after a pause 250-350 us, 41-49 writes a
  block.

Three approaches to the cost of talking to the client during a run:
- (A) **answers in batches**, the input taken at once: built, see above.
  Strengths: small, inside pipeline.c and reader.c. Weaknesses: an answer
  can wait for others; the right batch depends on the client.
- (B) a thread of its own for the pipes, so that no statement thread sits
  in read() or write(). Not built: a third thread on two cores, and the
  client is woken as often as before. The useful half of it is in A: the
  writing happens without the lock.
- (C, unusual) **answers only when a core is free for the client**: no
  time or count, the engine writes when one of its threads has nothing to
  begin. Built as one of A's rules. Alone it is "everything at the end" for
  a run that never runs dry: measured as that (scratch build: block 6.3 ->
  5.1 ms, but the bench's keyword part 15.0 -> 17.5 ms, 200 short answers
  left for the client to parse after the engine had finished), which is why
  A's batches are bounded.

## Results (2026-12-23 11:08-11:19 CET, 2 cores, Intel(R) Xeon(R) Processor @ 2.10GHz (model 207), AVX-512 + AMX; full sizes)
The machine is noisy (the same program differs by 10% between minutes,
benchmarks that this branch does not touch move by up to 10% between the
two columns), so the methods alternate: tests/bench.py, 8 runs each,
medians, best times in brackets, milliseconds. This table at 3e0e3f9
(before the merge with main, which touches none of this code); the merged
commit is measured below it.

| Benchmark | current default (ahead) | this method (batched) |
|---|---|---|
| vec1m_r95 / _f10 / _f1 / _f01 | 6.4 (5.2) / 5.6 (4.3) / 5.5 (4.4) / 3.9 (3.2) | 5.3 (4.7) / 4.9 (4.2) / 4.3 (4.1) / 3.3 (2.8): x1.21 / 1.15 / 1.29 / 1.18 |
| vec1m_r99 / _f10 / _f1 / _f01 | 6.2 (5.4) / 5.6 (4.7) / 5.4 (4.0) / 3.7 (3.1) | 6.0 (5.2) / 5.0 (4.2) / 4.7 (3.9) / 3.6 (2.7): x1.02 / 1.12 / 1.16 / 1.03 |
| vec1m_exact / _f10 / _f1 / _f01 | 8.5 (7.3) / 7.2 (6.0) / 5.5 (4.3) / 4.0 (3.1) | 7.3 (6.7) / 5.9 (5.1) / 4.7 (4.0) / 3.0 (2.7): x1.16 / 1.23 / 1.17 / 1.35 |
| vec1m_scan | 9.3 (7.9) | 8.6 (7.2): x1.09 |
| vec_exact / vec_index_query | 1.6 (1.4) / 7.3 (5.2) | 1.4 (1.2) / 7.0 (5.3): x1.14 / 1.04 |
| vec_filter50 / vec_filter1 | 4.0 (3.0) / 5.7 (4.0) | 3.4 (2.9) / 4.3 (3.5): x1.16 / 1.30 |
| keyword / hybrid | 19.6 (14.3) / 13.9 (11.9) | 16.8 (13.7) / 13.9 (11.1): x1.17 / 1.00 |
| range / join3 | 30.7 (24.5) / 7.6 (6.7) | 28.1 (21.9) / 6.7 (5.5): x1.09 / 1.13 |
| not touched: group_by / pk_lookup / index_lookup | 80.2 (78.2) / 327.6 / 579.8 | 88.3 (79.2) / 330.8 / 547.6: x0.91 / 0.99 / 1.06 |
| not touched: load_rows / vec_index_build / vec1m_build / pk_lookup_prepared | 414.5 / 38.9 / 82.4 / 262.1 | 415.3 / 37.3 / 91.9 / 251.2: x1.00 / 1.04 / 0.90 / 1.04 |

The 21 benchmarks that send SELECTs to run side by side: x1.14 together
(geometric mean); the 7 others x0.99 (noise: --requests, CREATE VECTOR
INDEX and loads never reach this code; group_by's five queries of 16 ms
are written at once by both methods, in the first A/B below it was
x1.12).
Command to repeat them: `python3 tools/statements_ab.py -n 8 --modes ahead,batched --only "vec1m*,vec_exact,vec_index_build,vec_index_query,vec_filter50,vec_filter1,keyword,hybrid,range,join3,group_by,pk_lookup,index_lookup"`

At the merged commit 751504b (12:15-12:42 CET, the same way):
- 6 runs each: vec1m_r95 6.9 (5.8) -> 7.2 (4.9) x0.96, the other eleven
  vec1m searches x1.26-1.55 (r99 9.0 -> 5.9, exact 9.3 -> 7.4, exact_f10
  8.8 -> 6.1, r95_f1 6.6 -> 4.6), vec1m_scan 10.0 -> 8.0 x1.24,
  vec_filter50 4.9 -> 3.4 x1.41, vec_index_query 8.8 -> 8.2 x1.07, hybrid
  13.6 -> 12.6 x1.08, join3 8.9 -> 6.3 x1.42; keyword 17.3 (15.8) -> 19.1
  (15.0) x0.90 and range 25.6 -> 27.8 x0.92 in that half hour, so these
  again:
- 10 runs each of keyword, range, join3, group_by alone: keyword 16.2
  (14.7) -> 15.9 (14.6) x1.02, range 27.8 (26.1) -> 26.7 (23.6) x1.05,
  join3 7.5 (6.4) -> 6.6 (5.3) x1.14, group_by 81.4 -> 81.6 x1.00.
So: vector searches and joins x1.1-1.4, keyword and range searches the
same within the noise (+-10% between runs here), nothing slower.

How the batch size was chosen (the same bench, earlier versions of the
method; geometric mean over the same benchmarks):
- batches of 16 or 1 ms, written with the lock held, 6 runs each: x1.06
  (vec1m x0.90-1.23, keyword x1.13);
- batches of 16 or 1 ms against 64 or 4 ms, written without the lock, 7
  runs each of three: x1.12 and x1.15 (vec1m_r95_f01 x1.21 and x1.48,
  vec_filter1 x1.09 and x1.30, keyword x1.00 and x1.03, range x1.02 and
  x0.95): searches want the larger batch, short statements not; hence
  the batch by the statements' time.
Blocks as the bench sends them, but each query once and many blocks
(tools/statements_blocks.py, 30 blocks x 3 rounds, pause 50 ms, file;
first version, 16 or 1 ms): vec r95 6.58 -> 5.82 ms a block (x1.13;
everything at the end 5.47), keyword 13.26 -> 12.55 ms for 200 (x1.06;
everything at the end 13.12; serial 18.28).
The engine alone is not changed by it: 24,000 keyword searches from a file
73 us each serial, 45-55 ahead, 45 batched.

## Tests
At the commit named above (751504b, main merged): tools/gate.sh ok with the
default (batched) and with MINIDB_STATEMENTS=ahead: full run 6388/6388,
checking quick run 1820/1820, statements_diff, statements_ahead,
statements_batches, row_write_same, sql_regress.
./minidb-threads (race detector, built at 751504b): statements_diff
--modes batched on the files of stages 3, 5, 8 and 11 (60 scripts, 4888
lines, 0 differ, no report); before the merge also statements_stress
--modes batched --seeds 2 and statements_batches (ok, no report). Over
all test files that tool does not finish on this build: one script's
serial run (nested replace() over long texts) takes more than the tool's
600 s under the race detector.
Before the merge (3e0e3f9, the same code in src/pipeline.c):
tools/statements_check.sh --quick on ./minidb ok (1494 scripts with
parallel, ahead and batched against serial, 0 of 56160 lines differ;
stress 12 seeds; statements_procs; statements_ahead); on ./minidb-check
statements_diff --modes batched 0 of 18720 lines differ, stress 2 seeds,
statements_batches ok.
`CC=clang ./build.sh` ok; `CC=clang ./build.sh check` compiles, but this
machine has no clang sanitizer library to link with; no gcc-12 here.
tools/statements_batches.py (new, in the gate): 300 bursts of 1-40
statements, each answered whole before the next is sent; 5 quick
statements with two slow ones behind them answered in under 1% of the
burst's time; 4000 quick statements handed over in 118 writes with
serial's answers; a client that starts reading a second late gets serial's
26 MB.

## Changes
- src/pipeline.c, pipeline.h: the method (due, send, send_all,
  print_ready; Pipeline.pend, sending, writing, sent); the trace line
  "statements batched: N answers of runs handed over in M writes".
- src/reader.c, reader.h: StmtReader.widen_full (reader_widen at the
  first full read); src/main.c sets it for the method.
- src/ahead.c: the method is `ahead` too; src/methods.c: the method,
  listed first (the default).
- tools/statements_blocks.py (blocks through the bench's own Engine, per
  method), tools/statements_batches.py (the checks above);
  tools/statements_diff.py, statements_stress.py, statements_check.sh,
  gate.sh know the method.
Nothing in the file format, build.sh, tests/ or the core types.
For the main agent's documentation: docs/USAGE.md lists the methods of
area statements and their variables (MINIDB_STATEMENTS_BATCH,
MINIDB_STATEMENTS_BATCH_US), docs/ARCHITECTURE.md the module pipeline.

## Risks and open points
- An answer can wait for the statements that are running when all cores
  have taken one and more wait behind them: quick statements followed by
  slow ones followed by more (when the slow ones are the last, the answers
  go out as the last is taken: check 2). The serial engine holds lines of
  quick statements the same way (output.c: "at most about HOLD_US and one
  statement"). Closing it would take a thread that watches the clock.
- The batch assumes a client that needs some microseconds an answer (the
  harness: 6-12). A much slower client would do better with smaller
  batches, a much faster one with larger; both variables are there.
- Not from this method, seen on the way (for "Ideas"):
  - A search in a bench block takes 160-200 us against 95-137 in the
    engine alone, all phases alike: the cores' second-level caches are
    shared with the client between blocks and during them. What a search
    reads every time (the lists' means in bytes, 768 KB at 1M rows, then
    7 arrays of nlist floats) is the largest part that is the same for
    every query: a level above the lists (groups of lists with rigorous
    bounds, the lists of a group scored only when its bound is reached)
    would shrink it to about 100 KB. It failed once with 44 coarse groups
    ("groups for the centroid pass"); the bench data wants groups as fine
    as its 300 clusters (lists of one cluster are 10 degrees apart,
    clusters 90).
  - The 1-bit scan (25 cycles a row, 3350 rows a search) could read the
    signs as 4-bit groups through a table of the query's 16 partial sums
    per group (pshufb over 64 rows at once, exact in the query): a layout
    by columns inside blocks of rows. Only unfiltered searches below recall
    1 scan that way.
  - Keyword searches run 1.4-1.6 times faster on two threads, vector
    searches 1.7-2.0: the trace says "runs ended for waiting on each
    other" for some keyword runs; which lock is not known.
  - Thread wake-ups here: 11 us when the core was busy 0.1 ms ago,
    100-130 us after 2 ms or more.

## Log (newest first)
2026-12-23 12:45 CET: main merged (ee60b3e), the gate on and off, the race
detector's run, the bench again at the merged commit: ready. Nothing left
to do here; the ideas found on the way are under "Risks and open points".
2026-12-23 11:50 CET: gate with the method on and off, statements_check
on the fast and checking builds, bench A/B of 8 rounds.
2026-12-23 11:05 CET: batch by the statements' time (4 to 64, 4 ms) after
the three-way A/B; writes without the lock; tools/statements_batches.py.
2026-12-23 10:55 CET: first version (16 answers or 1 ms, lock held),
tools/statements_blocks.py.
2026-12-23 10:45 CET: branch and this file; measurements with scratch
scripts (blocks through bench.Engine, an event log in a scratch build).
