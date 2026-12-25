# Proposal: index_numbers idle
Status: ready
Checked at: 6bdfbd7 (main b7e5bac merged)
Switch: MINIDB_INDEX_NUMBERS=idle (new) | create (what main does); asks to become the default: yes

## Idea
The first item of "Ideas" in EXPERIMENTS.md, from the decision on
exp/vector_scan-prepared: a bulk load of vectors makes the lists of an ivf index
(vector_scan clusters) and CREATE VECTOR INDEX takes them over; what is left of the
statement is measuring (the estimate's numbers, `ivf_est_ready`; ivf_rank's slacks for
0.95 and 0.99, `ivf_rank_calibrate`): 27-75 ms, 98% of `vec_index_build` and
`vec1m_build`. Measured at the load it only moved (dropped for that). Here it is measured
when no input has come for 100 ms after the load (`db_idle` -> `vectors_idle`, where
rows that wait are placed already): nobody waits for it, and an index that is created
while the table is still the same takes the numbers over and measures nothing.

An index has the same numbers with `idle` and with `create`, always:
- Measured ahead is only what CREATE VECTOR INDEX of ivf_rank measures whatever the
  recall target of the moment is (`rank_prepare`), and only if ivf_rank is the default
  method.
- Only on lists that have no numbers and no dead slot (measuring moves nothing in them
  then), and only after a bulk load (16,384+ rows or an eighth of the table), not after
  single rows: a table that gets a row now and then is not measured again and again.
- The numbers are marked with the table's version and row count (`Ivf.ahead`). When an
  index takes the lists (`index_data` after `vclusters_take`) they stay only if it is an
  ivf_rank index and the table is as it was; else they are thrown away, the lists are as
  if nothing had been measured, and CREATE measures as before. A later bulk load with a
  pause after it measures again.
- The measuring ends when input comes: a stop is asked in its loops (`ivf_stop_set`,
  the same `input_waits` that `store_save_indexes` gets); what was half made is thrown
  away and it is tried again at the next idle moment.

Approaches considered:
1. **Numbers measured ahead, taken by an index while the table has changed by less than
   a quarter** (as an index keeps its own numbers; the first version on this branch).
   Less code, and the gain stays when rows come between. But then an index had other
   numbers than with `create`: with 20,000 rows added to 100,000 between the measuring
   and CREATE, searches at 0.95 answered with recall 0.984 instead of 0.973 (both above
   the target, but not the same rows), and which of the two came out depended on a pause.
   Replaced by 2.
2. **This: marked with the table's state, kept only for that state.**
3. **Stopped inside a measurement when input comes** (part of 2 now): without it a
   statement that came while it measured waited for the rest of the estimate's part,
   tens of milliseconds.
4. **Unusual: measured by a thread of its own while the main thread reads on.** The
   lists would be read by a search and written by the measuring at once. Not built.

## Results
Two runs, each with main and this branch (`idle` and `create`) in turn on the same
machine (2 cores, gcc fast build); seconds, medians (tests/bench.py, 4 digits from its
CSV). Run A: main de14f83 against f69e5cc, the machine quiet. Run B: main 57ebb27 against
4f5e211 (main merged), the machine busier.

The gain needs a pause after the load: the 100 ms, plus 30 ms (200,000 rows) to 75 ms
(1M) of measuring. bench.py has that pause in a first run with a seed, while the client
computes the true answers between the load and the first timed block (1 s for
`vec_exact`, 20 s for `vec1m_scan`); it stores them in /tmp/minidb-bench-data/truth_*.json,
so later runs with the same seed on the same machine send the first block within
milliseconds, and nothing is measured ahead. Both measured. For the first kind bench.py
ran with TMPDIR set to a directory of my own, whose truth files were removed before
every run (the harness's own files were not touched):

| first run with a seed | A: main | idle | create | B: main | idle | create |
|---|---|---|---|---|---|---|
| vec_index_build (n 6) | 0.0305 | 0.0005 | 0.0309 | 0.0541 | 0.0011 | 0.0499 |
| vec1m_build (n 3) | 0.0911 | 0.0008 | 0.0722 | 0.1046 | 0.0012 | 0.1128 |
| vec_exact | 0.0014 | 0.0014 | 0.0016 | 0.0058 | 0.0043 | 0.0057 |
| vec_index_query | 0.0096 | 0.0072 | 0.0070 | 0.0085 | 0.0166 | 0.0106 |
| vec_filter50 | 0.0057 | 0.0037 | 0.0032 | 0.0043 | 0.0077 | 0.0063 |
| vec_filter1 | 0.0049 | 0.0047 | 0.0043 | 0.0052 | 0.0069 | 0.0076 |
| vec1m_scan (n 3) | 0.0214 | 0.0203 | 0.0134 | 0.0208 | 0.0360 | 0.0245 |

The blocks other than the two builds scatter in such runs, whatever the method (main
and `create` run the same code): the program that computes the true answers has just
used a core for seconds. vec1m_scan again in run B, 6 rounds: idle 0.0173, create 0.0319
(vec1m_build 0.0009 and 0.1085).

| later runs (true answers stored) | A: main | idle | create | B: main | idle | create |
|---|---|---|---|---|---|---|
| vec_index_build (n 6) | 0.0278 | 0.0287 | 0.0282 | 0.0375 | 0.0360 | 0.0372 |
| vec1m_build (n 3) | 0.0613 | 0.0628 | 0.0620 | 0.0761 | 0.0776 | 0.0826 |
| vec_exact | 0.0010 | 0.0011 | 0.0010 | 0.0016 | 0.0016 | 0.0014 |
| vec_index_query | 0.0048 | 0.0051 | 0.0049 | 0.0077 | 0.0072 | 0.0066 |
| vec_filter50 | 0.0023 | 0.0024 | 0.0023 | 0.0036 | 0.0031 | 0.0030 |
| vec_filter1 | 0.0029 | 0.0029 | 0.0029 | 0.0043 | 0.0039 | 0.0042 |
| vec1m_scan (n 3) | 0.0057 | 0.0062 | 0.0058 | 0.0074 | 0.0072 | 0.0104 |

No gain there, and no loss: no idle moment comes, and the code that runs is main's.

The same flow by hand with a pause of 0.5 s before every block (12 rounds, ms; A, then
B): exact 1.25 / 1.50 / 1.26 and 1.95 / 1.72 / 1.77, build 29.35 / 0.46 / 29.72 and
37.84 / 0.65 / 38.77, 100 searches 5.49 / 4.97 / 5.05 and 7.51 / 6.60 / 7.92, filter50
2.84 / 2.77 / 2.89 and 4.10 / 3.65 / 3.90, filter1 3.65 / 3.61 / 3.64 and 5.11 / 5.30 /
4.92; the answers of all three the same in every round.

CREATE VECTOR INDEX by the pause after the load (ms, run B; `create`: 38.3-41.0 at
200,000 rows, 74.1-78.4 at 1M):

| pause | 200,000 rows | 1M rows |
|---|---|---|
| 0.105-0.11 s (input comes while it measures) | 33.1, 36.4 | 85.9 |
| 0.12-0.13 s | 17.3, 8.5 | 72.1 |
| 0.14-0.2 s | 0.3 | 19.2 (0.16 s), 0.4 |
| 0.5-1 s | 0.3, 0.4 | 0.3 |

(Run A: 0.2 ms from 0.13 s on at 200,000 rows, 0.5 ms from 0.16 s on at 1M.) The block
of 10 exact searches that arrives while it measures took 1.2-3.2 ms at 200,000 rows
(1.7-2.1 without) and 2.1-2.3 ms at 1M (1.9-3.8 without) in run B, 1.0-1.7 (1.0-1.1) and
1.7 (1.8-2.8) in run A: the stop costs about a millisecond at most.

With rows between the measuring and the index (run A; 100,000 + 20,000 in one
statement, no pause after them): CREATE 25.6 ms as with `create` (24.8), the same answers
at 0.95 and 0.99 with and without filters; with a pause after them 0.7 ms (30.0), the same
answers; with 3,000 single rows and a pause 28.5 ms (31.7), the same answers.

## Tests
- `tools/gate.sh` at 6bdfbd7 (main b7e5bac merged): ok with `idle` (the default on this
  branch) and with MINIDB_INDEX_NUMBERS=create; `tools/index_numbers_same.py` there: 8
  rounds, 3 rounds --file, 2 rounds with the checking build, 0 differ. The first run
  with `create` stopped at `./minidb-check probe_procs.py --rounds 5 --seed 171026`,
  which main b7e5bac alone fails (below); the second run passed.

At 4f5e211 (main 57ebb27 merged; b7e5bac after it changed joins, scans and foreign
keys, nothing that this branch touches):
- `tools/gate.sh`: ok with `idle` and with MINIDB_INDEX_NUMBERS=create. Two runs with
  `idle` before the one that passed stopped
  at probes that main 57ebb27 alone fails with the same seeds:
  `./minidb probe_cold_write.py --rounds 12 --seed 166835` (seed 166845, batch 41: a
  UNIQUE error whose hint names another row in the process that has not read the table:
  `u.n, u.m = 74, 35` against `74, 0`) and `./minidb probe_json_skim.py --n 8000 --seed
  169435` (`->` and `->>` with '$.a' on an object that has the key "a\0u0062": NULL,
  sqlite3 gives that key's value).
- `tools/index_numbers_same.py` (new; 3 rounds and 1 round --file with the checking
  build are in `tools/gate_probes.sh` now): the same bursts with the same pauses to
  `idle` and to `create`, the outputs the same bytes. 12 rounds (2,607 statements),
  2 rounds with 120,000 rows, 6 rounds --file, 3 rounds `--method ivf_est`, 2 rounds
  `--method ivf_probe`, 3 rounds with the checking build, 2 rounds with the threads
  build (no report), 2 rounds with the clang build: 0 differ; at f69e5cc the same and
  24 rounds more (5,203 statements). The bursts change the table between the measuring
  and CREATE in most rounds (rows in one statement or one by one, DELETE, UPDATE, a
  transaction rolled back, another recall target).
- `tools/probe_first_use.py` (main's, with both idle works in `db_idle`): 0 differ.
- `tools/test_all_methods.sh`: 39 ok (with INDEX_NUMBERS=idle and =create).
- `tools/warnings.sh` on the changed files: none. `tools/macos.sh`: ok.
  `tools/arm64.sh`: 1820/1820. `CC=clang ./build.sh`: quick tests 1820/1820.
  gcc-12 is not installed here.

## Changes
- `src/vclusters.c`: `vectors_idle` measures after it has placed the rows that wait;
  `vectors_loaded` notes whether the load was a bulk load (`Db.behind_bulk`).
- `src/vindex.c`: `vindex_measure`, `vindex_numbers_idle`; `index_data` settles numbers
  measured ahead when an index takes the lists.
- `src/ivf_rank.c`, `src/ivf.h`, `src/ivf_int.h`: `ivf_ahead_begin`,
  `ivf_ahead_settle`, the mark in `Ivf`.
- `src/ivf_est_make.c`, `src/ivf_rank.c`: `ivf_stop_set`, `ivf_stop_asked` and the
  checks in the measuring loops (with no stop set: one load of a pointer per check).
- `src/exec.c` (`db_idle` hands `input_waits` on), `src/exec_int.h`, `src/methods.c`.
- `tools/index_numbers_same.py`, two lines in `tools/gate_probes.sh`.

## Risks and open points
- The gain depends on a pause of 0.13-0.14 s (200,000 rows) to 0.16-0.2 s (1M) after
  the load.
  A client that sends CREATE VECTOR INDEX right after the load, and every bench run
  after the first with a seed, gets nothing (and loses nothing).
- A bulk load into a table with vectors that never gets an index costs 30-75 ms of
  both cores once, in a moment without input.
- Not measured ahead: in server mode (`db->hub`), inside a transaction, with another
  default method than ivf_rank, on lists with dead slots or with the numbers of an index
  that was dropped, after single-row inserts.
- `ivf_stop_set` is one process-wide stop: fine while only the main thread measures
  ahead, with no statement running.
- `db_idle` runs this before main's saving of indexes and first_use's column copies;
  each of the three looks at the input, and a later one does not start once input waits.

## Seen on main, not from this branch
- Three probe seeds that the gate drew fail on main b7e5bac alone, every time:
  `tools/probe_procs.py --rounds 5 --seed 171026` (round seed 171030, also alone with
  `--rounds 1 --seed 171030`; fast and checking build: `FAILED: INSERT OR REPLACE INTO
  t2 VALUES (4409, …` of 800 rows after another session's COMMIT),
  `tools/probe_cold_write.py --rounds 12 --seed 166835` (round seed 166845, batch 41:
  the UNIQUE error's hint names another row, `74, 35` cold against `74, 0` warm) and
  `tools/probe_json_skim.py --n 8000 --seed 169435` (the key written "a\0u0062").
- With the default `statements` method an approximate search answers now and then with
  another row of the same recall from one run to the next (main de14f83, the bursts of
  `tools/index_numbers_same.py --seed 113` without MINIDB_STATEMENTS=serial: one
  `LIMIT 50` search at 0.95 after a bulk INSERT and a DELETE, in 4 of 16 runs; with
  MINIDB_STATEMENTS=serial in 0 of 10). The tool therefore runs both processes with
  serial statements.
- Two things measured on main b7e5bac while looking for more work that statements do
  for the first time (each block of the vector groups sent three times with pauses;
  nothing else found: second and third passes cost what the first costs):
  - After a 1M load and a pause of 0.5 s or more, one of the first two blocks of 50
    exact searches takes 26-48 ms instead of 6-8 (MINIDB_THREADS=1: 37-48 instead of
    12-14, the second block in 5 of 5 runs): 27 ms of user time more, no page faults,
    the same functions in the profile (`vcache_bound_copy`, `top_rows`). The memory is
    slow once; it looks like the machine under the virtual one, not like work of the
    engine. bench.py's first run with a seed shows it as vec1m_scan 13-36 ms
    (stored true answers: 6-7).
  - Blocks of ten INSERTs of 1,000 vectors into the indexed table of 200,000 rows take
    9-10 ms, but the third takes 80-130 ms (with one thread the third, seventh and
    tenth of twelve: 117, 118, 214 ms; `ivf_est_added` in the profile): numbers of the
    index measured again inside an INSERT as the table grows. That could wait for an
    idle moment like the measuring of this proposal; not built.

## Log (newest first)
2026-12-25 04:15 UTC: ready at 6bdfbd7: main had moved to b7e5bac; merged, both gates and
the tool again.
2026-12-25 03:40 UTC: gates on and off, the tool on all builds and the numbers repeated
at 4f5e211 with main 57ebb27 merged (run B).
2026-12-25 02:45 UTC: main moved to 57ebb27 (first_use ahead merged) while the proposal
was written; merged it (db_idle: the numbers first, then main's saving of indexes and
column copies), status back to in progress until the gates and numbers are repeated.
2026-12-25 02:40 UTC: ready at f69e5cc. Numbers on the quiet machine, both kinds of
bench runs; gates on and off, the tool on all builds.
2026-12-25 01:45 UTC: found that bench.py stores the true answers (no pause in later
runs: no gain there), and that the first version changed approximate answers when rows
came between the measuring and CREATE; rebuilt as approach 2 (marked with the table's
state, bulk loads only), the tool extended with changes between, --file, serial.
2026-12-25 00:55 UTC: the stop inside the measuring; tools/index_numbers_same.py.
2026-12-25 00:25 UTC: branch from main 1d149ea; first version: vectors_idle measures
for lists without an index.
