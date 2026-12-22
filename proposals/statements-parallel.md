# Proposal: statements parallel
Status: ready
Checked at: 7964a52 (merged with main at 0aa35f0; the commit after it changes only this file)
Switch: MINIDB_STATEMENTS=parallel (the other method: serial = the behaviour before); asks to become the default: yes (on this branch it is: listed first in methods.c)

## Idea
A client that does not wait for answers leaves several complete statements
waiting in the input while one runs on one core. tests/bench.py sends all
statements of a measured part in one write; so does every script piped
into `./minidb --json`. The SPEC wants statements run in order, each as
soon as it is read. For statements that only read, the order they run in
shows only in the order of their answers. So a run of consecutive SELECTs
that already wait is worked on by several sessions at once, over the same
tables, and each answer is printed when all before it are. Anything that
is not a plain SELECT is a barrier: every earlier statement is finished
first, it runs alone on the main session as before, and what follows sees
its effect.

How (src/pipeline.h has the full description):
- (With 7 or more worker threads the main thread only hands statements
  out: while it ran a long one the others would run dry. Not measurable
  on this machine; MINIDB_THREADS=9 and 24 pass the tools.)
- Reader sessions (exec.h "Sessions that only read"): a `Db` in memory
  whose catalog holds references to the main session's tables for the
  length of a run, as the server's sessions hold them (rows_threaded on
  during a run, cache sets with their locks). One per thread: the main
  thread has one too and runs statements itself whenever it has none to
  hand out, so nothing waits for a sleeping thread to wake; together as
  many threads as `threads_max()`, none of them fanning out further
  (`threads_alone`), so MINIDB_THREADS still bounds the program.
- The main session runs nothing during a run: the tables do not change
  under the readers. A run starts only when the main session is outside a
  transaction, has no changes waiting for their commit (area commits),
  and has every table of the branch in memory as the file has it
  (`store_all_ready`); every statement handed out is checked against
  commits of other processes (`db_reader_fresh`): one that arrived after
  such a commit ends the run and is run by the main session, which reads
  the commit first.
- A reader gives a statement back when it is not for it: not a SELECT
  after all, `minidb_branches`, `minidb_sessions`, `pragma_…()` listings
  (the main session's own state). Then the run ends, and that statement
  and all after it are run by the main session in order.
- When it pays: the main loop times the SELECTs it runs itself (one in
  four while they are short). A run starts when two wait and the recent
  ones took 20 us or more (MINIDB_STATEMENTS_MIN_US; 0 = always, for
  tests); it ends when its statements turn out shorter than 10 us, or when
  they wait for each other (most of the first ones went to sleep and had
  the processor for under 70% of their time: one lock they all need). A
  key lookup (2 us) never starts one.
- embed(): its "one thread at a time" turn made two readers wait for each
  other. A reader thread now computes outside the turn (the forward pass
  is what `bert_embed_many`'s threads already run side by side; the turn
  still guards the cache of recent results). Outputs are byte-identical.

Why this is within the SPEC: answers come in input order, one line per
statement, flushed when printed; a statement still starts as soon as it is
read (nothing waits for more input); writes are untouched, so a printed
line is committed as before; a SELECT sees every write before it in the
input and every commit another process finished before the SELECT was
sent. Nothing looks at what the statements are for: any client that sends
SELECTs without waiting gets it (hard rule 3). The hidden tests send
whole files the same way: with MINIDB_STATEMENTS_MIN_US=0 every pair of
waiting SELECTs in the public tests runs side by side (below).

The three approaches written down for the area (how the statements of one
connection are scheduled):
- (A, built here) **parallel**.
- (B) **batched**: a run of waiting statements of one shape (the same
  search with another query vector) answered by one pass: the centroid
  pass as one matrix product for all of them, lists read once. Would also
  gain on one core (the centroid pass is bound by memory), but only for
  vector searches, and it changes the search code itself. Not built.
- (C, unusual) **ahead**: while a statement runs, the idle core prepares
  the next ones without touching tables: parses them, converts the
  384-number literal, computes embed() of constant texts. Safe behind
  writes too, but gains only the constant part. Not built; (A) covers the
  read case, (C) would add something only for SELECTs between writes.

## Results (2026-12-22 20:06-21:25 UTC, 2 cores, Intel(R) Xeon(R) Processor @ 2.30GHz with AVX-512 and AMX; bench sizes "full", database file)
Serial against parallel in turn, in this run, at 9471ed0 (main 97f9e15
merged; the one commit of main merged after it, bb06756, changes joins
only). The machine is noisy: benchmarks that nothing here touches move by
10-20% between alternating runs, and the same comparison made twice
differs (earlier runs of today are given beside the tables). So three
views.

1. As tests/bench.py times it: each batch once, right after its setup
   (`python3 tools/statements_ab.py -n 3 --only …`, medians, seconds; the
   1M group with `-n 9 --only vec1m_…`, at b95e076):

| Benchmark | current default (serial) | this method | |
|---|---|---|---|
| vec_exact (10 queries) | 0.0017 | 0.0013 | x1.31 |
| vec_index_query (100) | 0.0090 | 0.0079 | x1.14 |
| vec_filter50 / vec_filter1 (50) | 0.0060 / 0.0071 | 0.0042 / 0.0044 | x1.43 / x1.61 |
| embed_query_minilm (per query, 20 in one write) | 0.0008 | 0.0008 (best 0.0005; 0.0007) | x1.00 |
| keyword (200) | 0.0185 | 0.0139 | x1.33 |
| hybrid (30) | 0.0186 | 0.0114 | x1.63 |
| range (1000) | 0.0461 | 0.0374 | x1.23 |
| join3 (100) | 0.0107 | 0.0088 | x1.22 |
| group_by (5) | 0.1207 | 0.0783 | x1.54 |
| vec1m_scan | 0.0179 | 0.0098 | x1.83 |
| vec1m_r95, _f10, _f1, _f01 | 0.0103, 0.0101, 0.0098, 0.0066 | 0.0071, 0.0060, 0.0058, 0.0037 | x1.45-1.78 |
| vec1m_r99, _f10, _f1, _f01 | 0.0127, 0.0105, 0.0080, 0.0048 | 0.0069, 0.0063, 0.0061, 0.0036 | x1.31-1.84 |
| vec1m_exact, _f10, _f1, _f01 | 0.0154, 0.0112, 0.0087, 0.0062 | 0.0097, 0.0075, 0.0049, 0.0036 | x1.49-1.78 |
| not touched: pk_lookup, index_lookup, pk_lookup_prepared | 0.2558, 0.5485, 0.2100 | 0.2550, 0.5233, 0.1966 | noise |
| not touched: load_rows, single_inserts, open_query | 0.5721, 0.0356, 0.0017 | 0.5364, 0.0358, 0.0019 | noise |
| not touched: vec_index_build, vec1m_build | 0.0355, 0.0915 | 0.0390, 0.0926 | noise |

   The same view in the four runs of the whole bench made earlier today
   (3 alternations each, at earlier commits; the first before the main
   thread ran statements too): vec_index_query x1.25, 1.23, 1.17, 1.90;
   vec_filter50 x1.54, 1.62, 1.20, 1.65; vec_filter1 x2.50, 1.83, 1.42,
   1.98; embed_query_minilm x1.40, 1.33, 1.60, 1.20; keyword x1.00, 1.47,
   1.16, 1.15; hybrid x1.79, 1.84, 2.12, 1.22; range x1.02, 1.30, 1.30,
   1.36; join3 (before main's faster joins) x1.45, 1.72, 1.58, 1.80;
   group_by x1.20, 1.37, 1.25, 1.33; the 1M group x1.24-1.88, 1.25-1.93,
   1.08-2.19, 0.99-1.42.

2. The same batches sent 9 times each, median of the 9, so the tables are
   warm (`python3 tools/statements_ab.py -n 5 --reps 9 --only …`, medians
   of 5 engine starts, seconds; batches with embed() are sent once):

| Benchmark | serial | parallel | |
|---|---|---|---|
| vec_exact | 0.0011 | 0.0010 | x1.10 |
| vec_index_query | 0.0090 | 0.0068 | x1.32 |
| vec_filter50 / vec_filter1 | 0.0054 / 0.0064 | 0.0038 / 0.0046 | x1.42 / x1.39 |
| embed_query_minilm | 0.0008 | 0.0006 | x1.33 |
| keyword | 0.0145 | 0.0103 | x1.41 |
| hybrid | 0.0277 | 0.0120 | x2.31 |
| range | 0.0250 | 0.0173 | x1.45 |
| join3 | 0.0107 | 0.0068 | x1.57 |
| group_by | 0.0722 | 0.0486 | x1.49 |

   (The same an hour earlier, at b95e076: x1.33, 2.00, 2.00 / 1.76, 1.60,
   1.78, 1.80, 1.74, 2.13, 2.11; pk_lookup 0.1961 -> 0.2038, index_lookup
   0.6299 -> 0.6037 there: the gate stays closed for them.)

3. 1M x 384, 50 queries a batch, 9 batches a setting, 2 engine starts a
   method (`python3 tools/statements_bench.py --n 1000000 --reps 9
   --rounds 2`, medians of 18, ms): scan 16.3 -> 11.1, r95 10.2 -> 6.6,
   r95_f10 9.1 -> 5.9, r95_f1 9.0 -> 5.7, r95_f01 4.8 -> 3.6, r99 12.0 ->
   7.0, r99_f10 9.5 -> 5.3, r99_f1 7.9 -> 5.1, r99_f01 5.5 -> 3.8, exact
   15.9 -> 9.1, exact_f10 10.8 -> 6.9, exact_f1 8.1 -> 5.0, exact_f01 5.7
   -> 3.7 (x1.32-1.81; at b95e076 an hour earlier x1.55-2.04, at c75ae3a
   x1.35-1.91 and x1.33-2.66).

What it costs where it does not help: with the gate closed (key lookups)
about 100 instructions a statement in the main loop (callgrind, portable
build, 30,000 lookups: 3,355.8M -> 3,360.0M instructions in all); a
statement inside a run about 1,200 instructions more than alone (locks,
the copy of its text, its own flush). 400 short embed() queries piped in,
engine alone: 252 -> 155 ms.

Why the first view gains less than the second: after a pause both ways
are slower here (a batch of 100 searches after 0.2 s of nothing: serial
10.5 instead of 8.5 ms, parallel 7.3 instead of 5.0), bench.py's batches
each come after one, and the second core takes 0.05-1.6 ms to wake (which
is why the main thread runs statements too).

Where the limit on 2 cores is: a trace of a run of 100 index searches
shows the two threads busy without gaps, 70-90 us a statement (4 ms for
the batch), while bench.py measures 6-7.5 ms: its own threads (the write
of 500 KB of statements, a read and json.loads per answer, about 25 us a
statement) need a core too, which serial leaves them and a run does not.
So with a statement of 80 us the most to gain here is about 1.5x, with
one of 300 us (the 1M searches) about 1.85x; on more cores than 2 the
client has one to itself and the readers scale with the rest.

Commands to repeat them: `python3 tools/statements_ab.py -n 3`,
`python3 tools/statements_ab.py -n 5 --reps 9 --only
vec_exact,vec_index_query,vec_filter50,vec_filter1,embed_query_minilm,keyword,hybrid,range,join3,group_by`,
`python3 tools/statements_bench.py --n 1000000 --reps 9 --rounds 2`
(the last needs tests/bench.py's data in /tmp/minidb-bench-data: run
`python3 tests/bench.py --only vec1m_scan` once).

## Tests
At 7964a52 (main 0aa35f0 merged): `tools/gate.sh` ok with the method on, off and
forced, and forced with MINIDB_THREADS=9 (one commit earlier);
statements_stress.py 30 seeds 0 differ; thread sanitizer: 8 + 4 stress
seeds (the 4 with MINIDB_THREADS=9), 19 unit scripts about joins, ranges
and indexes, probe_index_agg and probe_nested forced: 0 reports;
`CC=clang ./build.sh` passes; tools/probe_commit_groups.py forced: 0
problems. The fuller list below was run at 3cd9d78 (main bb06756 merged)
unless a commit is named; since then only main's range speed-up (0aa35f0)
and the last change here (the main thread only hands out when there are 7
or more workers) came. Three settings:
the method on (the default here), off (MINIDB_STATEMENTS=serial), and
forced (MINIDB_STATEMENTS_MIN_US=0: every pair of waiting SELECTs is a
run; with the default gate the tests' statements are too short to start
one, so "forced" is the setting that tests the method):
- `tools/gate.sh`: ok in all three (full tests 6388/6388 fast build,
  checking build quick run 1820/1820, sql_regress with ./minidb-check,
  statements_diff.py).
- `tools/statements_check.sh` (./minidb and ./minidb-check; at 9471ed0):
  statements_diff.py 448 scripts (every test file and every
  unittests/sql script as one script, memory and file), 17410 lines, 0
  differ, 1112 runs with 9854 statements in them, 30 given back;
  statements_stress.py 40 + 4 seeds (10 with the checking build), 66592
  lines, 0 differ (20 more seeds at 3cd9d78: 0 differ);
  statements_procs.py: 0 stale answers (15 of 30 when db_reader_fresh is
  made to answer true: the tool sees it).
- `tools/test_all_methods.sh`: 26 of 26 ok (9471ed0). `./build.sh unit`:
  16 ok (c75ae3a).
- Thread sanitizer (gcc -fsanitize=thread, built outside build.sh, see
  Risks), runs forced, 0 reports in all of: the 178 test scripts, 10
  stress seeds, statements_procs.py, 12 probes of tools/ through a
  wrapper (probe_nested, autoindex, semi, window, col_topk, recursive,
  compound, window_agg, colagg, filter_scan, aggorder, unrun: the same
  reports as serial), probe_join_plans (all at 9471ed0); every
  unittests/sql script but replace_growth and text_limit (over 150 s
  there; at cd110e5); and again at 3cd9d78: the 18 unit scripts about
  joins, indexes and subqueries, 6 stress seeds, probe_join_plans,
  probe_nested, probe_semi.
- `python3 tests/bench.py --quick` through the thread sanitizer build
  (all groups but the server's, the openings and the write-only ones),
  with the default gate and forced: 32 benchmarks ok both times, 0
  reports (c61e47f).
- tools/probe_commit_groups.py (main's, area commits) with the method on,
  off and forced: 100 rounds, 24860 lines, 0 problems (cd110e5);
  tools/probe_join_plans.py forced: 2000 joins, 0 wrong.
- Fuzzer, forced, 420 s (at 845cc5d): 8065 runs of 40 statements, 0
  problems.
- Other compilers: `CC=clang ./build.sh` passes, quick tests pass with
  it. `CC=clang ./build.sh check` compiles but cannot link here (this
  machine has no sanitizer runtime for clang). **gcc 12 is not installed
  here: not checked.** The changed files compile without a warning with
  gcc 13 at -O1, -O3, -Os and -fno-inline with -Wmaybe-uninitialized.
- `./build.sh portable`: builds, statements_diff.py passes with it.
  `tools/arm64.sh`: 1820/1820. `python3 tests/edge.py --only
  threads,memory`: ok (MINIDB_THREADS=1 uses 1.00 cores, =2 1.94) (all
  at 9471ed0's parent merge cd110e5 or later).
- embed() outputs, serial against forced parallel, 160 texts of 1-300
  words, both models, methods default, bert_int8, bert_amx, bert_f32:
  byte-identical (c75ae3a).

## Changes
New: src/pipeline.c, src/pipeline.h (the runs: window of statements in
flight, workers, answers in order, the gate); tools/statements_diff.py,
statements_stress.py, statements_procs.py, statements_check.sh,
statements_ab.py, statements_bench.py, bench_reps.py.
Changed:
- main.c: the loop looks at each statement once (pipeline_look) and hands
  runs to pipeline_run; idle moments start the readers' threads once the
  program has worked 5 ms. (Merged with area commits' loop of af40df1: the
  next waiting statement is told to the session before each statement the
  main session runs itself; reader_more and reader_peek are shared.)
- reader.c/.h: reader_more (is the next statement complete in memory?),
  reader_next_ready (reader_next that never waits), reader_ended.
- exec.c/.h, exec_int.h: reader sessions (db_reader_open/ok/fresh/attach/
  detach, db_execute_read), Db.reader, Db.need_serial, db_serial_only.
- store.c/.h: store_all_ready. scan.c, tablefunc.c: the statements given
  back. methods.c: area statements. threads.c/.h: threads_alone
  (threads_run on such a thread runs its jobs one after the other).
- embed.c: embed_text computes outside the turn on a threads_alone thread.
- hashmap.c/.h: hm_copy (a copy walked in the same order: hints list
  tables, and a search takes the first vector index that fits, in the
  catalog's hash order; readers must answer as the main session would).
  vindex.c: vindex_map_copy_same; the MINIDB_VTIME switch per thread.
- colindex.c/.h, access.c, narrow.c: colidx_auto_add (already taken into
  main as 455cf84). hub.c/.h: hub_choose_kernels exported.
- tools/gate.sh: runs tools/statements_diff.py (about 10 s).
Nothing in the file format, build.sh, the core value types, tests/, docs/.

## Risks and open points
- It rests on the read path being safe for several sessions on one
  table, which until now only the server needed. Two places were not:
  Table.auto_keys (two readers adding an automatic index at once: a crash
  in unittests/sql/auto_index_join.sql once every pair of SELECTs ran side
  by side; fixed, in main since 455cf84) and vindex.c's `timing` switch
  (benign; fixed). Everything the tools below reach is clean under the
  thread sanitizer, but a lazily built structure that no public test,
  unit script, probe or stress seed touches from two readers at once
  could still hide one. New read-path code that changes anything on a
  shared Table needs the same care as for the server; gate.sh now runs
  statements_diff.py, and `tools/statements_check.sh` with
  ./minidb-threads is the stronger check.
- `./build.sh threads` does not build on main with gcc 13
  (constraint.c:855 'key' may be used uninitialized, -O1 with
  -fsanitize=thread). I built the thread sanitizer binary with
  -Wno-error=maybe-uninitialized, outside build.sh, and changed nothing
  there.
- Tables that are not in memory (a process that opened a large existing
  file and has not read the table: cold.c) never start a run: readers
  have no file. Such processes stay serial.
- Readers have no pager, so a reader that is first to need index data
  kept in the file (ivf, keyword index) builds it from the rows instead.
  In practice the main session runs the first SELECT (the gate needs one
  timed) and loads it.
- Memory: up to threads_max() statements' memory and answers at once
  (30 answers of 26 MB behind slow statements: peak 268 -> 340-370 MB on
  2 cores); answers waiting for an earlier one are bounded at 64 MB
  before no further statement is begun.
- Only `--json`. `--requests` and the server's connections are as before
  (a connection's waiting requests could be run the same way: not built).
- The gate is a threshold on statement time, not a measurement of the
  gain: statements bound by one lock are caught (and left alone for the
  next 128 candidates, doubling), statements bound by memory bandwidth
  are not (they gain little, and lose little).
- The first batch after a pause gains least (above); waking the second
  core is slow on this virtual machine.
- Docs are not changed here (they are the main agent's): USAGE
  "Switchable methods" (statements: parallel / serial,
  MINIDB_STATEMENTS_MIN_US, MINIDB_STATEMENTS_TRACE=1 or 2), ARCHITECTURE
  (pipeline, reader sessions, the areas list), DEVELOPMENT (the tools).

## Found on the way (not changed here)
- In a process that made its own tables on a file, `Db.all_ready` never
  becomes true (store_ready sets it only after reading a table from the
  file), so store_begin never takes its early return for read statements
  (`!in_txn && !write && all_ready && !pager_newer`) and pins and
  refreshes every time. store_all_ready() (added here for the gate) is
  the test it would need. Measured in a scratch copy (all_ready set from
  store_all_ready in store_begin when no lock is held; full tests pass):
  300,000 key lookups piped in on a file, engine alone, medians of 9
  alternating runs: 842 -> 799 ms, by indexed column 834 -> 793 ms (about
  0.13 us a statement, 5%; the best runs 724 -> 719 and 780 -> 733: small
  next to the noise). In memory the same lookups take 628 ms.
- tests/bench.py's batches come after pauses; on this machine that alone
  costs 1-2 ms a batch whatever the method (README's "warm-up").

## Log (newest first)
2026-12-22 22:12 UTC: main moved again (0aa35f0: ranges; its loop now tells
the output whether a statement waits: kept in the merged loop). With 7 or
more workers the main thread only hands out. tests/bench.py --quick
through the thread sanitizer build: 0 reports. Ready at 7964a52.
2026-12-22 21:38 UTC: after the proposal was marked ready: the store_begin
finding measured (Found on the way), and a trace of a run next to
bench.py's own time (Results, the limit on 2 cores). No code change.
2026-12-22 21:35 UTC: ready at 3cd9d78. Since 19:26 main moved five times
(455cf84, af40df1, 395100f, 97f9e15, bb06756), each merged and checked
again. af40df1 (area commits: single changes that wait share a sync)
touched the same loop in main.c and the reader: merged by hand (the
session is told the next waiting statement before each statement the main
session runs; a run never starts with a commit group open;
statements_stress.py got bursts of single changes for it). Numbers
measured again at 9471ed0 (joins are faster in main now: join3 0.033 ->
0.011 s serial).
2026-12-22 19:26 UTC: final numbers (above). Before them, since 16:15:
- 16:30: WITH … INSERT/UPDATE/DELETE told from WITH … SELECT before a run
  starts (it was begun and given back, with the window behind it); long
  job buffers given back and answers held back bounded (30 answers of 26
  MB: peak 1 GB -> 0.35 GB, serial 0.27); the cost of handing the tables
  to the readers counted in the gate; fuzzer 420 s with every pair of
  SELECTs in a run: 8065 runs of 40 statements, 0 problems; main merged
  (6227b91).
- 17:05: runs judged by voluntary sleeps as well as processor time (the
  time ratio alone ended runs next to a busy client: bench.py's own
  threads take a core); one cheap look per statement in the main loop
  (callgrind: 210 -> ~100 instructions a statement with the gate closed).
- 17:20: no fixed cap on readers (window of 8 statements a thread, 32 at
  least); main merged (0ce64c5).
- 17:35: with MINIDB_STATEMENTS_MIN_US=0 the gate's sql_regress failed
  now and then on unittests/sql/auto_index_join.sql: two readers pushed
  an automatic index key onto the same Table.auto_keys (narrow.c,
  access.c: a plain vec_push on a shared table; the server had the same
  race). colidx_auto_add: one adder at a time, the array never moves
  while it has entries, the count is published last. statements_diff.py
  now also runs unittests/sql (446 scripts). Audit of everything else a
  SELECT writes on a shared table (grep of all statics and of Table
  fields written in read-path files): all atomic, locked or per thread.
  Thread sanitizer over all unit scripts (2 too slow for it:
  replace_growth, text_limit) and 12 probes of tools/ with runs forced
  (probe_nested, autoindex, semi, window, col_topk, recursive, compound,
  window_agg, colagg, filter_scan, aggorder, unrun: same reports as
  serial): no report.
- 18:30: a batch of 10 searches after a pause was slower in runs than
  serial (2.75 against 2.33 ms): a trace of the first run showed one
  reader starting 0.2-1.6 ms after its statement was handed out (waking
  the second core). Now the main thread runs statements too, on a reader
  session of its own, whenever it has none to hand out, and looks for
  arrived input before each one; one thread fewer is started. The same
  batch: 2.29 ms (serial 2.3-3.0); bench vec_exact 0.84x -> 1.43x; the
  1M batches as before. The readers' threads are started at an idle
  moment once the program has worked 5 ms (0.07-0.13 ms off the first
  run).
- 19:26: main merged (455cf84, which took colidx_auto_add from here).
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
EXPERIMENTS (table, ideas). Premise measured before building, with the
server (the bench's 1M x 384 data, the bench's 50 queries over one
connection against the same 50 split over two, medians of 7, twice): r95
9.2/9.3 -> 6.3/8.5 ms, r95 f10 13.4/11.6 -> 9.1/8.2, r99 11.4/11.1 ->
7.8/9.8, exact 19.6/22.3 -> 12.9/12.6, exact f10 16.4/14.0 -> 10.4/9.5
(1.25-1.65x, with a Python client that itself needs a core). Branch made.
