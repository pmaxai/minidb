# Proposal: statements ahead
Status: in progress
Checked at: (nothing built yet; branch made from main 7620f71)
Switch: MINIDB_STATEMENTS_AHEAD=on|off (or a third method of area statements, to be settled when it is built); asks to become the default: yes, if the numbers hold

## Idea
Approach (C) of area statements (EXPERIMENTS.md "statements: waiting
SELECTs on all cores", "Considered with it"), for what the method parallel
does not reach: statements that are not SELECTs. While the main session
runs a statement, the text of the next one already waits in memory (the
main loop looks at it anyway: reader_peek, for area commits and the
output). Parsing it needs no table: a second thread parses it into an
arena of its own meanwhile, and the main session then runs the tree
instead of parsing (execute() takes a parsed statement already, as
prepared statements give it one).

Where it pays: long statements whose parse is a large share of their
time, that is INSERTs of many literal rows (the load_rows benchmark:
1000 statements of 1000 rows in one transaction).

## Results (premise only; 2026-12-22 23:07 UTC, 2 cores, Intel(R) Xeon(R) Processor @ 2.30GHz)
Where a bulk load of literal rows spends its instructions (callgrind,
portable build of main 7620f71, 200 statements `INSERT INTO big VALUES` with
1000 rows each as tests/bench.py writes them, in one transaction, on a
file; 848M instructions, 4240 a row):

| part | share |
|---|---|
| parse_statement_params (parse_literal_row 30.3%, in it parse_double 8.7%) | 35.3% |
| exec_insert (table_insert_bulk 8.5%, row_new_bulk 5.5%, cons_check 4.7%) | 30.6% |
| store_commit, at COMMIT | 27.8% |
| reader_next | 3.3% |

So with the parse on another core the main thread has 65% of its work
left: load_rows 0.53 s -> about 0.35 s at best (x1.5), if the second
thread is awake when it is needed (it has the time: 35 against 65).
Nothing built or timed yet.

| Benchmark | current default | this method |
|---|---|---|
| load_rows | 0.51-0.62 s (today's runs) | not built |

## Tests
None yet. Planned: the full tests and tools/statements_diff.py with
parsing ahead forced for every statement (no length limit), in the fast,
checking and thread sanitizer builds; tools/probe_commit_groups.py (the
statements it helps are the ones area commits groups).

## Changes
Planned: main.c (the loop hands the peeked statement to the parser thread
and takes its tree), pipeline.c or a small file of its own (the thread,
one slot, the hand-over), exec.c/.h (db_execute for a tree parsed
elsewhere: execute() has the parameter). Nothing in the file format,
build.sh or the core types.

## Risks and open points
- Is the parser a pure function of its text and arena? To check first:
  statics and per-thread state in lexer.c, parser.c, parse_expr.c,
  parse_ddl.c (name_probe is per thread; the limits that give
  too_complex count heights, not stack).
- The tree may point into the statement's text (Insert.lits strings):
  the text handed to the parser is the reader's buffer at the peeked
  place, which stays where it is until the reader's next refill, and
  reader_next hands out exactly that place next (StmtReader.ahead): to
  assert in the code.
- A statement that fails to parse ahead is parsed again by the main
  session the usual way (same error, same position).
- Waking a sleeping thread takes 0.05-1.6 ms on this machine (measured
  for the method parallel) against 0.3-0.5 ms a statement: the parser
  thread must stay awake between statements of a load (spin for a
  bounded time), and the main thread must never wait for a parse that has
  not begun (take the statement back and parse it itself).
- Gate: only statements of some kilobytes (parse of 10 us and more), and
  never inside a run of SELECTs.
- The commit's 27.8% (encoding and writing the rows at COMMIT) could be
  overlapped the same way; that is storage code (main's), not part of
  this.

## Log (newest first)
2026-12-22 23:07 UTC: premise measured (above), plan written, nothing built. Next
step: check the parser for shared state; a first version that parses
every peeked statement of 4 KB or more on one helper thread; then
`python3 tools/statements_ab.py -n 5 --only load_rows` with the switch off
and on (the tool sets MINIDB_STATEMENTS: give it the new variable).
