# Proposal: statements parallel
Status: in progress
Checked at: (not yet)
Switch: MINIDB_STATEMENTS=parallel (the other method: serial = today's behaviour); asks to become the default: yes, if the numbers below hold

## Idea
A client that does not wait for answers (the benchmarks send all statements
of a measured part in one write; so does every script piped into
`./minidb --json`) leaves several complete statements waiting in the input
while one runs on one core. The SPEC wants them run in order, each as soon
as it is read. For statements that only read, "in order" is only visible in
the order of the answers: so a run of consecutive SELECTs that is already
waiting can be worked on by several sessions at once, over the same tables,
and their answers printed in input order. Anything that is not a plain
SELECT is a barrier: every earlier statement is finished first, it runs
alone on the main session as today, and what comes after it sees its effect.

This uses what the server already has (stage 16): tables shared by
reference, cache sets with their locks, `rows_threaded`. The helpers are
sessions of their own (a `Db` each, in memory, without a file) whose
catalog holds references to the main session's tables for the length of a
run of SELECTs; the main session does nothing meanwhile, so the tables do
not change under them.

The three approaches written down for the area (how the statements of one
connection are scheduled):
- (A, built here) **parallel**: waiting SELECTs on all cores, answers in
  order. Expected: up to 2x on 2 cores for every read benchmark whose
  statements take tens of microseconds or more (all vector searches,
  hybrid, joins, GROUP BY), nothing for clients that wait for each answer,
  a loss for tiny statements unless a cost gate keeps those serial.
  Weakness: everything the read path builds lazily must be safe for
  threads (the server's tests and `./build.sh threads` cover it).
- (B) **batched**: a run of waiting statements of one shape (the same
  search with another query vector) answered by one pass: the centroid
  pass as one matrix product for all of them, lists read once. Would also
  gain on one core (the centroid pass is bound by memory), but only for
  vector searches, and it changes the search code itself.
- (C, unusual) **ahead**: while a statement runs, the idle core prepares
  the next ones without touching tables: parses them, converts the
  384-number literal, computes embed() of constant texts. Safe behind
  writes too, but gains only the constant part (5-20 us of 200-300 us for
  a vector search; about half of a hybrid search).

Premise measured before building (2026-12-22, 2 cores Xeon 2.30 GHz, the
bench's 1M x 384 data, `./minidb serve`, the bench's 50 queries over one
connection against the same 50 split over two connections, medians of 7,
twice): r95 9.2/9.3 -> 6.3/8.5 ms, r95 f10 13.4/11.6 -> 9.1/8.2, r99
11.4/11.1 -> 7.8/9.8, exact 19.6/22.3 -> 12.9/12.6, exact f10 16.4/14.0 ->
10.4/9.5 (1.25-1.65x; with a Python client that itself needs a core).

## Results (date, machine: nproc and CPU model, data size)
(none yet)

## Tests
(none yet)

## Changes
(planned) new: src/pipeline.c/.h (the queue, the helper sessions, answers
in order); main.c (the loop hands runs of waiting SELECTs to it); reader
(is another complete statement waiting?); exec.c (a session that may only
read and gives a statement back otherwise); methods.c (area statements).
No change to the file format, build.sh or the core types.

## Risks and open points
- Thread safety of what SELECTs build lazily on shared tables in a
  session without a hub (column indexes, caches): to be checked with
  `./build.sh threads` and the whole test suite with the method forced on
  for every pair of waiting SELECTs (MINIDB_STATEMENTS_MIN_US=0).
- Session state the helpers must have: PRAGMA vector_recall (thread-local),
  changes(), last_insert_rowid(), temp tables, the branch.
- A file another process writes to: a statement must see every commit that
  was finished before it was read.
- Tiny statements (lookups by key, ~2 us): must stay serial (cost gate).

## Log (newest first)
2026-12-22 16:15 UTC: all benchmark groups measured (tools/statements_ab.py,
tools/bench_reps.py). embed() was the one loss: its "one thread at a time"
turn made two readers wait for each other while each computed without the
helpers (embed_query 0.62 -> 0.86 ms). Now a reader thread computes outside
the turn (the forward pass is the same code bert_embed_many's threads run
side by side; outputs byte-identical): 400 short queries 197 -> 134 ms.
Runs whose statements wait for each other are ended (processor time
against elapsed time of every 4th statement) and not tried again for a
while. Hints and index choice follow the catalog's hash order: the
readers' maps are now copies walked in the same order (hm_copy).
tools/statements_stress.py (random bursts of SELECTs between every kind
of barrier, serial against parallel, memory and file): 40 seeds 56034
lines 0 differ; checking build 12 seeds, thread sanitizer 18 seeds: no
report. tools/statements_procs.py: another program commits while a run
goes on: no stale answer in 30 commits (15 without the freshness check).
Next: merge main, gate with the method on and off, clang, final numbers.
2026-12-22 15:38 UTC: tools/statements_diff.py (every public test file's SQL
as one script, serial against parallel with every pair of waiting SELECTs
in a run, in memory and on a file: 178 scripts, 12016 lines, 0 differ; 489
runs, 7233 statements in them, 20 given back). The same with the checking
build (0 reports) and the thread sanitizer build (0 reports after one fix).
Fixed on the way: a statement given back before anything was printed
(WITH … INSERT) wrote to a NULL buffer; each worker closes its own session
(json marks are per thread: a leak report); vindex.c's `timing` switch
(MINIDB_VTIME, read on first use) was a plain static that two sessions
searching at once both write: now per thread (the server had the same
race). `./build.sh threads` fails on main with gcc 13 (constraint.c:855
'key' may be used uninitialized, at -O1 with -fsanitize=thread): built here
with -Wno-error=maybe-uninitialized, not changed. Next: the other
benchmark groups and the cost gate, a stress script for lazy builds under
two readers, another process committing meanwhile.
2026-12-22 15:22 UTC: first version works (src/pipeline.c, reader_more /
reader_next_ready, reader sessions in exec.c). Full tests 6388/6388 with
MINIDB_STATEMENTS_MIN_US=0 (fast build). First numbers, 1M x 384 on a
file, tools/statements_bench.py (the bench's way of sending, 50 queries a
batch, medians of 18 batches a method, 2 engine starts each): scan 20.0 ->
9.2 ms, r95 11.4 -> 5.6, r95_f10 10.4 -> 5.3, r99 9.7 -> 6.8, exact 17.9
-> 8.7, exact_f10 13.6 -> 6.2 (1.4-2.3x). Found on the way: in a process
that made its own tables on a file, Db.all_ready never becomes true (it is
only set after a table was read from the file), so store_begin pins and
refreshes for every read statement; the gate here asks the tables
themselves (store_all_ready). Next: differential tool over all test files
(serial against forced parallel, memory and file), ./build.sh threads,
checking build, the other benchmark groups and the cost gate.
2026-12-22 15:10 UTC: first explorer run. Read SPEC, ARCHITECTURE,
EXPERIMENTS (table, ideas). Premise measured with the server (above).
Branch made.
