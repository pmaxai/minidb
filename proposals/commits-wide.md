# Proposal: commits wide
Status: ready
Checked at: 1c94160 (merged with main at 491ace3; the commit after it changes only this file)
Switch: MINIDB_COMMITS=wide (new) | grouped (the default on main) | single; asks to become the default: yes (on this branch it is: first in `methods.c`)

## Idea
Method grouped lets short changes that wait in the input share a commit: statements of
up to 1 ms and 16 KB of text, in groups of up to 2 ms. Two benchmarks send a few
statements that each take a little longer, one after the other, and every one pays for
its own sync (traced with a shim around `fdatasync`, main 95540c8, this machine):

| timed part | statements | syncs | time in them |
|---|---|---|---|
| `vec_index_insert` | 10 INSERTs of 1,000 vectors (1 ms each until the commit) | 16-18 | 22-28 ms of 56-63 |
| `embed_docs_potion` | 20 INSERTs of 100 texts, 57 KB each | 20 | 17-24 ms of 60-78 |
| `single_inserts` | 10,000 INSERTs of a row | 12-17 | 10-14 ms of 56-71 |

Method wide: a group that holds back fewer than 32 answers may go on after its 2 ms,
for up to 100 ms, and its statements may take up to 20 ms and be up to 1 MB of text
each. Everything else is method grouped: the same statements may wait (INSERT, UPDATE,
DELETE outside a transaction, no triggers, no foreign keys, the table ready), the next
one must be in memory whole, another process that wants the file ends the group, a
printed line is durable.

Approaches considered:
1. **Wider limits for everything (tried, not kept).** One group of 100 ms for all 10,000
   single inserts: 2 syncs instead of 17, and slower (0.053 -> 0.069 s): the client reads
   and parses the answers on the other core while the next statements run, and gets
   them all at the end instead.
2. **Slow statements do not count as the group's time (tried, not kept).** The 1,000
   vectors take 0.6-1.4 ms until their commit, on both sides of "slow": the groups broke
   in two or three.
3. **By the number of answers held back (built).** Many quick statements end their
   group after 2 ms as ever (hundreds of answers); few longer ones go on. The same rule
   covers what lies between (statements of 0.2 ms: groups of 32 instead of 10).
4. **Unusual, not built: a group over the end of a read.** A statement whose successor
   has only begun to arrive commits alone (the 20 statements of texts make 3-4 groups: the
   first 64 KB read, then 1 MB reads). It could wait if the input is read without
   blocking and the group is written before the program waits. With all 20 in one read
   (a hack: the pipe widened at the start) 4 syncs became 3: about 1 ms. Left alone.

## Results (2026-12-24, 2 cores, Intel Xeon 2.80 GHz Cascade Lake, no AMX; full size)
`python3 tools/ab.py -n 9 --bench vec_index_insert,embed_docs_potion,single_inserts MAIN
THIS`, the two programs in turn, medians (best) in s. The machine's disk was slow in
the first round and quick in the second; every round is one run of the tool.

| Benchmark | main | this branch | |
|---|---|---|---|
| vec_index_insert (95540c8, 14:20) | 0.060 (0.055) | 0.045 (0.040) | x1.33 |
| vec_index_insert (95540c8, 15:15) | 0.036 (0.034) | 0.033 (0.031) | x1.09 |
| vec_index_insert (491ace3 merged, 15:50) | 0.042 (0.036) | 0.033 (0.032) | x1.27 |
| embed_docs_potion (14:20) | 0.067 (0.056) | 0.048 (0.040) | x1.40 |
| embed_docs_potion (15:15) | 0.038 (0.035) | 0.030 (0.026) | x1.27 |
| embed_docs_potion (merged, 15:50) | 0.050 (0.040) | 0.037 (0.029) | x1.35 |
| single_inserts (14:20 / 15:15 / 15:50) | 0.064 / 0.042 / 0.045 | 0.065 / 0.041 / 0.049 | |
| single_inserts alone, `-n 15` (merged) | 0.059 (0.041) | 0.057 (0.047) | the same |

Syncs with wide: the 10 INSERTs of vectors 2 (one commit of 15 MB: 12-13 ms, where ten
commits took 22-28 ms: most of a sync is the bytes), the 20 of texts 4 (5.5-6.6 ms),
the single inserts as before (12-15). What is left of `vec_index_insert` is copying:
55 million instructions for the 10 statements (callgrind), about 10 ms of 30, the rest
is the 15 MB of vectors moving five times (file, temporary table, rows, cells, pages).
Not timed by a benchmark: the keyword documents' load (400 INSERTs of 45 KB, which
grouped never groups) 1.07-1.19 -> 0.82-0.93 s.

## Tests
At 1c94160:
- `tools/gate.sh` with `MINIDB_COMMITS=grouped`: ok. With the default (wide): the full
  run 6388/6388, statements and row_write checks, checking build and unit tests pass;
  the probes stopped at `probe_cold_ends.py --seed 122404`, which fails the same way on
  main 491ace3 and with grouped (see Risks). The probes run again (another seed): all
  pass; then sql_regress 204 ok and the quick checking run 1820/1820.
  (Before the merge, on 95540c8: the same, there main's `probe_norowid.py --seed 120551`
  stopped the gate, in the same way on main.)
- `tools/probe_commit_groups.py`, which compares with single, kills the program, lets
  three processes write one file and fills the disk, now takes `--method` (default: the
  program's default method) and `--big`: statements of some thousand rows (1-20 ms, up
  to 300 KB of text), kills while groups of them are open (the file must hold the first
  m statements whole, m at least the lines seen), three processes with statements of
  2,000 rows. 0 problems for wide in 100 rounds each, also on the checking build (35
  rounds); for grouped, too. It has teeth: with answers printed before their commit it
  reports the kill of big statements and the kill of small ones.
- `CC=clang ./build.sh` ok and its quick run 1820/1820 (no gcc-12 here);
  `tools/warnings.sh src/commits.c src/methods.c`: none; `tools/macos.sh` ok;
  `tools/arm64.sh` 1820/1820.
- `tools/test_all_methods.sh` (it reads minidb_methods): every method of every area
  ok, wide, grouped and single 1820/1820 each.

## Changes
- `src/commits.c`: the limits of method wide next to grouped's (`goes_on`,
  `db_next_is`); 25 lines.
- `src/methods.c`: the method, first of its area (the default); grouped's note says
  its limits.
- `tools/probe_commit_groups.py`: `--big`, `--method`, `killed_big`, big statements
  for several processes.
- Nothing in the file format, `build.sh` or the core types. For main's documentation:
  `docs/USAGE.md` (the `MINIDB_COMMITS` row, "JSON output"), `docs/ARCHITECTURE.md`
  (`commits` in the list of areas), `docs/STORAGE.md`.

## Risks and open points
- Answers are held back longer: up to 100 ms for a group of few statements (2 ms
  before), and, as before, for as long as the statement after them runs. Only a client
  that has sent the next statement already is concerned; a crash loses statements that
  were not answered, as before.
- A group is one commit: up to 31 statements of up to 1 MB of text are in memory as
  changes until it is written (a transaction of that size).
- The gains follow the disk: where a sync costs little (15:15) they are 9% and 27%,
  where it costs more 33% and 40%.
- Found on main while the gate ran, not part of this change: `tools/probe_cold_ends.py
  --rounds 8 --seed 122401` (seed 122404: `SELECT min(big) FROM t WHERE name IS NOT NULL
  AND r = (0 + 0 * 2.220446049250313e-16) AND k = 3` gives NULL, SQLite 14) on 491ace3;
  `tools/probe_norowid.py --rounds 150 --seed 120490` (seed 120551: `changes()` 6,
  SQLite 5) on 95540c8.
- Open: the group over the end of a read (approach 4); requests (`--requests`) still
  commit one by one.

## Log (newest first)
2026-12-24 16:00 CET: main 491ace3 merged (no conflict), gates, compilers and the
benchmarks again: ready. Nothing more planned on this branch.
2026-12-24 14:40 CET: built and measured; the probe extended (`--big`, `--method`).
2026-12-24 14:10 CET: found with a shim around fdatasync that the two benchmarks pay a
sync per statement.
