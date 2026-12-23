# Proposal: statements ahead
Status: ready
Checked at: bf8e4e8 (merged with main at 4040129)
Switch: MINIDB_STATEMENTS=ahead (new; the default on this branch) | parallel (the default of main) | serial; asks to become the default: yes

## Idea
Approach (C) of area statements (EXPERIMENTS.md "statements: waiting
SELECTs on all cores", "Considered with it"), for what the method parallel
does not reach: statements that are not SELECTs. While the main session
runs a statement, the texts of the next ones already wait in memory.
Parsing them needs no table: a second thread parses the next two into
arenas of its own (src/ahead.c), and the main session runs each tree
instead of parsing (execute() takes a parsed statement already, as
prepared statements give it one). `ahead` is `parallel` plus this; for
SELECTs nothing changes.

Where it pays: long statements whose parse is a large share of their
time, that is INSERTs of many literal rows (load_rows: 1000 statements of
1000 rows in one transaction; the parse is 35% of its instructions and
0.11 of the 0.25 ms a statement takes before the COMMIT).

What it took (each measured, see "Results"):
- Two statements ahead, not one (reader_peek2). With one, the second
  thread can only begin a statement when the main thread has taken the
  one before; parsing (0.11-0.14 ms) and running (0.15 ms) take about
  the same time, so one of the two threads always waited: x1.04.
- Input in pieces of 1 MB once a long statement that is not a SELECT was
  seen (reader_widen: the read size, and F_SETPIPE_SZ on a pipe). With a
  pipe of 64 KB and statements of 44 KB, the next statement was whole in
  memory for 35% of the statements only; now for 96%. By itself the
  wider input gains nothing (measured with a scratch build).
- The second thread stays awake for 0.1 ms after a parse: waking it took
  20-60 us, a third to a half of a parse.
- A statement asked for whose parse has not begun when its turn comes is
  parsed by the main thread as always (never waited for), so the main
  thread takes over when the second one falls behind.

It protects itself: statements shorter than 4 KB
(MINIDB_STATEMENTS_AHEAD_MIN, bytes; 0 for tests: every statement) and
SELECTs are not parsed ahead, nor statements longer than 4 MB (two trees
more in memory); when the trees of 32 statements in a row saved the main
thread nothing (they parse in microseconds, or the second thread got no
core and the main one waited for it), the next 64 are left alone, then
128, up to 8192. The thread is started by the first statement asked
for; with MINIDB_THREADS=1 there is none.

## Results (2026-12-23 00:23-01:30 UTC, one run; 2 cores, Intel(R) Xeon(R) Processor @ 2.30GHz, AVX-512 + AMX; full sizes)
The machine is noisy (the same program differs by 10-20% between
minutes), so every comparison alternates the two methods; medians, best
times in brackets. The first three lines are of f79a87e (main at
3f64f18 merged), the others of the same code before that merge; at the
commit named above, 6 runs each in a noisy quarter of an hour: load_rows
0.591 (0.483) -> 0.514 s (0.441), x1.15.

| Benchmark | current default (parallel) | this method (ahead) |
|---|---|---|
| load_rows, 10 runs each | 0.486 s (0.436) | 0.408 s (0.373): x1.19 |
| the same load, tools/statements_load.py, 7 runs each: whole | 0.513 s (0.502) | 0.434 s (0.425): x1.18 |
| ... before the COMMIT's answer / the COMMIT | 0.248 / 0.266 s | 0.168 / 0.266 s |
| load_rows, 15 runs each (earlier, a noisier half hour) | 0.517 s (0.457) | 0.465 s (0.374): x1.11 |
| load_rows in the whole benchmark, 4 runs each | 0.580 s (0.486) | 0.455 s (0.406): x1.27 |
| the same load in memory (statements_load.py --memory), 9 runs each | 0.265 s (0.236) | 0.186 s (0.156): x1.43 |
| pk_lookup, 15 runs each | 0.232 s (0.189) | 0.230 s (0.203) |
| single_inserts, 15 runs each | 0.033 s (0.024) | 0.028 s (0.022) |

The trace of a load with ahead: `959 asked for, 930 taken (24 waited for,
1.4 ms), 29 not begun in time, 0 left alone; parsing 104.7 ms`: 105 ms of
parsing left the main thread, which waited 1.4 ms for it (in noisier
minutes: 128 ms and 8 ms).

All other benchmarks, whole benchmark 4 runs each in turn (41 lines):
between x0.76 and x1.60, no pattern but one: the 14 vec1m_* lines were
x0.76-1.09 (and x0.54-0.88 in an earlier run of 3 each, where ahead ran
second twice). Their sessions have no statement that is parsed ahead
(trace: `0 asked for`; the second thread is never started), so I
measured them apart with both programs alive at once and every batch
sent to each in turn (tools/statements_bench.py --interleave, 30 batches
each): x0.91-1.08, mean 0.99, best times equal within 3%. The differences
in the whole benchmark are the machine's slow minutes falling on one
method's session.

Commands to repeat them:
`python3 tools/statements_ab.py --modes parallel,ahead -n 15 --only load_rows,single_inserts,pk_lookup`,
`python3 tools/statements_ab.py --modes parallel,ahead -n 4` (an even n: both orders),
`python3 tools/statements_load.py -n 9 [--memory]`,
`python3 tools/statements_bench.py --modes parallel,ahead --interleave --reps 15 --rounds 2`.

What is left of load_rows: the COMMIT is now more than half of it (rows
encoded and packed into pages: 1.17G of the load's 4.22G instructions,
0.25-0.28 s); see the last point under "Risks and open points".

Where a load of literal rows spends its instructions (callgrind, portable
build of main 7620f71, 1M rows as tests/bench.py writes them, one
transaction, on a file; 4.22G instructions): parse 35.6%, exec_insert
30.6%, store_commit 27.6% (enc_value 10.6%, apply_leaf 13.8%), reader
3.4%.

## Tests
On 2 cores, gcc 13.3 unless said. The gate three ways, CC=clang
./build.sh and statements_ahead (fast, clang) at the commit named above;
everything else at f79a87e, that is before main's commits dccfc64 and
4040129 were merged (they touch none of the files this branch changes
and nothing of the parser), except where "(61779df)" says: the same code
before main's six commits up to 3f64f18 (of the parser they change one
local variable).
- tools/gate.sh (fast build and full tests 6388/6388, statements_diff,
  statements_ahead, checking build, sql_regress, quick checking run
  1820/1820): ok with the method on (default), off
  (MINIDB_STATEMENTS=parallel) and forced
  (MINIDB_STATEMENTS_AHEAD_MIN=0 MINIDB_STATEMENTS_MIN_US=0: every
  waiting statement parsed ahead, every pair of SELECTs a run).
- tools/test_all_methods.sh: 27 ok. ./build.sh unit: all ok.
  tools/arm64.sh: 1820/1820. tests/edge.py --only threads,memory: ok
  (cores busy 1.00 with MINIDB_THREADS=1, 1.93 with 2).
  tools/probe_commit_groups.py default and forced: 100 rounds, 0
  problems.
- CC=clang ./build.sh (clang 18.1): builds, quick tests 1820/1820,
  statements_ahead ok. ./build.sh portable: the same. gcc-12 is not
  installed here: not checked.
- tools/statements_check.sh (fast and checking build: statements_diff
  900 scripts for parallel and ahead, statements_stress 40 + 4 + 10
  seeds in turn, statements_procs, statements_ahead 22 + 7 seeds): ok, 0
  differ, 0 stale.
- Thread sanitizer (private build script: ./build.sh threads fails on
  main with gcc 13, constraint.c:855, see the statements-parallel
  proposal): statements_ahead 6 seeds, statements_stress --modes ahead 4
  seeds, statements_diff --modes ahead for the 89 test files in memory:
  no report. (61779df): also the test files on a file, the 136 scripts
  of unittests/sql in memory (2 over my time limit of 150 s under the
  sanitizer: replace_growth, text_limit, as with parallel),
  statements_procs --mode ahead: no report. One report on the way,
  fixed: ahead_done read slot states without the lock.
- Fuzzer with everything forced, checking build, 200 s: 3922 runs
  of about 40 statements, 0 problem inputs; (61779df)
  400 s: 5715 runs of about 40 statements, 0 problem inputs.
- The second thread sleeps when nothing is asked for: after a load, with
  the input open and silent for 2 s, the program used 0.01 s of
  processor time (a first version spun there: the flag it watches was
  not cleared when a statement asked for was called off).

## Changes
- New: src/ahead.c, src/ahead.h (the thread, three slots, the gate).
- src/main.c: the loop asks for the next two statements' trees and takes
  the current one's; settles everything before a run of SELECTs and at
  the end.
- src/reader.c/.h: reader_peek2 (StmtReader.ahead2), reader_widen
  (StmtReader.chunk; F_SETPIPE_SZ, Linux only, ignored when refused).
- src/exec.c/.h: db_execute_parsed (execute() had the parameter).
- src/methods.c: {"statements", "ahead"} first.
- tools: statements_ahead.py (new: loads of long and short statements
  with errors, written in pieces of random sizes, against serial),
  statements_load.py (new: the load with the COMMIT timed apart),
  statements_diff.py and statements_stress.py (--modes; ahead compared
  too, with everything forced), statements_ab.py (--modes),
  statements_bench.py (--interleave), statements_check.sh and gate.sh
  (statements_ahead.py added: 3 seeds, 2 s).
Nothing in the file format, build.sh, tests/ or the core types.

## Risks and open points
- The parser on another thread: lexer.c, parser.c, parse_expr.c and
  parse_ddl.c have no statics that change and no per-thread state, and
  call nothing outside but db_error (into the caller's DbError); the
  thread sanitizer finds nothing.
- The text of an asked-for statement must not move while it is parsed.
  It does not: the reader moves its buffer only when it is asked for a
  statement it does not have whole, and the two asked for are whole and
  are the next two handed out. Before a run of SELECTs (pipeline_run
  reads on by itself) and at the end everything asked for is settled
  (ahead_settle). ahead_take settles a slot whose turn has come even if
  its text is not the statement's (cannot happen; then the tree is not
  used).
- One thread more than MINIDB_THREADS computes while a statement that
  itself uses all threads runs and a long statement waits behind it: for
  the length of that parse, plus 0.1 ms awake. tests/edge.py --only
  threads passes (cores busy 0.99 with MINIDB_THREADS=1, 1.92 with 2).
- The pipe is made larger (1 MB) for the writer too, from the first long
  statement that is not a SELECT. Nothing I know depends on its size;
  refused (EPERM for a user with many pipes) it stays as it is and less
  is gained. The statements after such a load are read 1 MB at a time
  too (pk_lookup after load_rows in the benchmark: no difference).
- Memory: up to three trees at once instead of one (each of a statement
  of at most 4 MB), freed when their statement has run.
- A review at quick size will see little: load_rows is 0.05 s there and
  the machine's noise is larger than x1.1. tools/statements_load.py
  shows the part before the COMMIT apart.
- Not part of this, an idea for the commit of a load: its rows are
  encoded into a batch buffer, each copied into a malloc'ed cell
  (btree.c make_cell), then into a page buffer, then into the pager's
  buffer (store_write.c writer_put, btree.c apply_leaf/pack_leaves,
  pager_write). Appended rows could be encoded as cells at once, on
  several threads, and packed into pages without the copies.

## Log (newest first)
2026-12-23 01:52 UTC: main moved twice while the checks ran (dccfc64,
4040129): merged, gate on/off/forced and clang again at bf8e4e8, ok.

2026-12-23 01:35 UTC: main's six new commits (3f64f18) merged, the
checks repeated at the merge (list under Tests), load_rows measured
again (x1.19, x1.18), status ready. Nothing open on my side. If it is
returned: the gain is small against this machine's noise in bad
minutes; tools/statements_load.py and the trace line show the mechanism
(parse time moved, time waited).

2026-12-22 23:40 UTC: first version built: one statement ahead gave
x1.04 on load_rows, two ahead with wide input x1.13. Fixed on the way: a
busy loop of the second thread after a statement asked for was called
off (the flag it watches is now cleared under the lock), an unlocked
read in ahead_done (thread sanitizer). Then: wide input only for
statements that are parsed ahead (not for long SELECTs: no gain measured
for batches of queries with input wide from the start, scratch build,
x0.95-1.22 around 1), the thread's stack as large as that of the threads
that run statements (16 MB), statements_bench.py --interleave to tell
the machine's noise from a difference.

2026-12-22 23:07 UTC: premise measured, plan written, nothing built.
