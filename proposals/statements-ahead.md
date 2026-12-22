# Proposal: statements ahead
Status: in progress
Checked at: (not yet: first version built and measured, the gate has not run)
Switch: MINIDB_STATEMENTS=ahead (new, the default on this branch) | parallel (the default of main) | serial; asks to become the default: yes, if the numbers hold in the full check

## Idea
Approach (C) of area statements (EXPERIMENTS.md "statements: waiting
SELECTs on all cores", "Considered with it"), for what the method parallel
does not reach: statements that are not SELECTs. While the main session
runs a statement, the texts of the next ones already wait in memory.
Parsing them needs no table: a second thread parses the next two into
arenas of its own (src/ahead.c), and the main session runs each tree
instead of parsing (execute() takes a parsed statement already, as
prepared statements give it one). `ahead` is `parallel` plus this.

Where it pays: long statements whose parse is a large share of their
time, that is INSERTs of many literal rows (load_rows: 1000 statements of
1000 rows in one transaction; the parse is 35% of its instructions and
about 0.11 ms of 0.25 ms a statement before the COMMIT).

Three things made the difference between x1.04 and x1.13:
- Two statements ahead, not one (reader_peek2): with one, the second
  thread can only begin a statement when the main thread has taken the
  one before, and parse (0.11-0.14 ms) and run (0.15 ms) take about the
  same time, so one of the two always waited for the other.
- Input in pieces of 1 MB once a long statement was seen (reader_widen:
  read size, and F_SETPIPE_SZ on a pipe): with a pipe of 64 KB and
  statements of 44 KB the next statement was whole in memory for 35% of
  the statements only; now for 96%.
- The second thread stays awake for 0.1 ms after a parse (waking it took
  20-60 us, half a parse).

It protects itself: statements shorter than 4 KB and SELECTs are not
parsed ahead; when the trees of 32 statements in a row saved the main
thread nothing (they parse in microseconds, or the second thread gets no
core and the main one waited for it), the next 64 are left alone, then
128, up to 8192.

## Results (first numbers, 2026-12-22 23:30 UTC, 2 cores, Intel(R) Xeon(R) Processor @ 2.30GHz; to be repeated in one run when the gate has passed)
| Benchmark | current default (parallel) | this method |
|---|---|---|
| load_rows, tests/bench.py, medians of 5 runs in turn | 0.497 s | 0.439 s (x1.13) |
| the same load from a scratch script (1M rows, file, a pipe, one write), medians of 9: all / before the COMMIT | 0.464 / 0.236 s | 0.410 / 0.172 s |
| 200 such statements in memory, script as standard input, medians of 9 | 56.8 ms | 42.9 ms |

The COMMIT at the end of load_rows (0.25-0.28 s of 0.50: rows encoded and
packed into pages, 1.17G of 4.22G instructions) is not touched by this;
see "Risks and open points".

Where a load of literal rows spends its instructions (callgrind, portable
build of main 7620f71, 1M rows as tests/bench.py writes them, one
transaction, on a file; 4.22G instructions): parse 35.6%, exec_insert
30.6%, store_commit 27.6% (enc_value 10.6%, apply_leaf 13.8%), reader
3.4%.

## Tests (so far)
- Full tests with MINIDB_STATEMENTS_AHEAD_MIN=0 (every waiting statement
  parsed ahead): 6388/6388.
- tools/statements_diff.py (448 scripts, serial against parallel and
  against ahead with everything forced): 0 differ.
  tools/statements_stress.py --modes ahead, 6 seeds: 0 differ.
- New: tools/statements_ahead.py (loads of long and short statements with
  syntax errors, key errors, tricky texts, written in pieces of random
  sizes; serial against ahead and ahead with everything forced, memory
  and file). Fast build 6 seeds, checking build 4 seeds: 0 differ; thread
  sanitizer build (private build script, see the statements-parallel
  proposal: ./build.sh threads fails on main with gcc 13) 4 seeds: no
  report, after one was fixed (ahead_done read a slot's state without
  the lock).
- Not yet: tools/gate.sh on/off, test_all_methods, unit tests, clang,
  portable, arm64, the fuzzer, the other sanitizer runs, edge.py threads.

## Changes
- New: src/ahead.c, src/ahead.h (the thread, three slots, the gate),
  tools/statements_ahead.py.
- src/main.c: the loop asks for the next two statements' trees and takes
  the current one's; settles everything before a run of SELECTs.
- src/reader.c/.h: reader_peek2 (StmtReader.ahead2), reader_widen
  (StmtReader.chunk; F_SETPIPE_SZ, Linux only, ignored when refused).
- src/exec.c/.h: db_execute_parsed (execute() had the parameter).
- src/methods.c: {"statements", "ahead"} first.
- tools/statements_diff.py, tools/statements_stress.py: --modes, ahead
  compared too.
Nothing in the file format, build.sh, tests/ or the core types.

## Risks and open points
- The parser on another thread: lexer.c, parser.c, parse_expr.c and
  parse_ddl.c have no statics that change and no per-thread state, and
  call nothing outside but db_error (into the caller's DbError); the
  thread sanitizer agrees so far.
- The text of an asked-for statement must not move while it is parsed.
  It does not: the reader moves its buffer only when it is asked for a
  statement it does not have whole, and the two asked for are whole and
  are the next two handed out. Before a run of SELECTs (pipeline_run
  reads on by itself) and at the end everything asked for is settled
  (ahead_settle). ahead_take settles a slot whose turn has come even if
  its text is not the statement's (cannot happen; then the tree is not
  used).
- One thread more than MINIDB_THREADS while a statement that itself
  uses all threads runs and a long statement waits behind it (for the
  length of that parse, plus 0.1 ms awake); none with MINIDB_THREADS=1.
  tests/edge.py --only threads measures processor time over wall time:
  to run.
- The pipe is made larger (1 MB) for the writer too. Nothing depends on
  its size that I know of; refused (EPERM for a user with many pipes) it
  stays as it is and less is gained.
- Memory: up to three trees at once instead of one (statements longer
  than 4 MB are not parsed ahead), freed when their statement has run.
- Review numbers at quick size will be noisy: load_rows is 0.05 s there.
- Not part of this, for a later experiment: the COMMIT of a load is now
  more than half of load_rows. Its rows are encoded into a batch buffer,
  each copied into a malloc'ed cell (make_cell), then into a page
  buffer, then into the pager (store_write.c writer_put, btree.c
  apply_leaf/pack_leaves): rows appended to a tree could be encoded
  straight into their leaf pages, and on several threads once the page
  each row falls into is known from the sizes.

## Log (newest first)
2026-12-22 23:40 UTC: first version built: one statement ahead gave
x1.04 on load_rows, two ahead with wide input x1.13 (numbers above). Fixed
on the way: a busy loop of the second thread after a statement asked for
was called off (the flag it watches is now cleared under the lock), an
unlocked read in ahead_done (thread sanitizer). Next step: tools/gate.sh
with MINIDB_STATEMENTS=ahead, =parallel and forced
(MINIDB_STATEMENTS_AHEAD_MIN=0 MINIDB_STATEMENTS_MIN_US=0), the other
checks listed under Tests, tools/statements_check.sh with
statements_ahead.py added, then the numbers again in one run
(tools/statements_ab.py needs the modes parallel/ahead) and the whole
benchmark for regressions (single_inserts, pk_lookup: their statements
are short, so nothing should be asked for).
2026-12-22 23:07 UTC: premise measured (above), plan written, nothing built. Next
step: check the parser for shared state; a first version that parses
every peeked statement of 4 KB or more on one helper thread; then
`python3 tools/statements_ab.py -n 5 --only load_rows` with the switch off
and on (the tool sets MINIDB_STATEMENTS: give it the new variable).
