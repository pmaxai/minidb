# Proposal: text_index pair_runs
Status: in progress
Checked at: - (branched from main b2a513e)
Switch: MINIDB_FTS_PAIRS=runs (new) | lazy (main's way since b2a513e) | 0 (no pairs); asks to become the default: yes

## Why now: main b2a513e made two scored benchmarks slower
`tests/bench.py` times only the queries, not the load. Since b2a513e ("word pairs … found
when phrases ask for them") the pairs of neighbouring words are no longer made while the
rows are loaded: the first phrases find theirs one by one (`find_one`), and once that has
cost half of all, `make_all` sorts all of them (44 ms for 200,000 documents). Both now
happen inside the timed parts. Full size, this machine (2 cores, Xeon 2.80 GHz, Cascade
Lake, no AMX), three runs in turn, `python3 tests/bench.py --only keyword,hybrid --bin …`:

| Benchmark | 7c6c3d3 (before) | b2a513e (main) |
|---|---|---|
| keyword | 0.019 / 0.019 / 0.018 s | 0.046 / 0.048 / 0.044 s |
| hybrid | 0.023 / 0.019 / 0.013 s | 0.072 / 0.069 / 0.062 s |

The quick size (20,000 documents) hides most of it. One process, as the bench runs it
(200,000 documents loaded by 400 INSERTs, then batches of queries; ms):

| Batch | 7c6c3d3 | b2a513e |
|---|---|---|
| the bench's 200 keyword queries, first time | 15.7 | 34.0 |
| … again | 11.1 | 10.0 |
| the keyword part of the 30 hybrid queries (LIMIT 50), first time | 4.0 | 47.5 |
| … again | 5.0 | 4.4 |
| load (400 INSERTs of 500 rows) | 780 | 610 |

`MINIDB_FTS_PAIRS=0` (no pairs at all): 31 ms for the 200 queries every time, so the pairs
are worth having.

## Idea
Keep what b2a513e gained (a load that does not look up every pair of neighbours in a
hash table; nothing made for a process that asks no phrase), and have the pairs ready
when a load is over.

Approaches considered:

1. **Runs (being built).** The pairs are kept as sorted runs, one per range of slots:
   whenever the rows without a run reach a run's size, their pairs are sorted the way
   `make_all` sorts all of them (two bucket sorts over a piece that fits the cache). A
   phrase's pair is the pieces of all runs one after the other (slots ascend from run to
   run), plus the few rows after the last run found as `find_one` finds them; the list
   is kept as the pair's own from then on, as now. Appended rows touch no run and need
   no upkeep unless their pair has a list of its own. An index made from the file stays
   lazy (no run until finding pairs has cost half of making them).
2. **No pair lists (unusual).** A phrase's rows found at query time from the forward
   index: the rows of the rarer word, both ids compared 8 or 16 at a time. Nothing to
   build or keep, but the cost grows with the rows that hold both words (the bench's
   phrases come from a Zipf vocabulary: often tens of thousands of rows). `find_one` is
   this without SIMD: 0.6 ms a phrase on average against 32 us with pairs.
3. **`make_all` on another thread.** Started when the index stops changing (the first
   MATCH after a write), phrases found one by one until it is done. On 2 cores the first
   batch of queries shares the cores with it, and the index must not change under it.

## Results
(to come)

## Tests
(to come)

## Changes
(to come)

## Risks and open points
(to come)

## Log (newest first)
2026-12-24 13:05 CET: runs built (`src/fts_pairs.c`): a small run per statement of rows (a
packed 64-bit record per neighbour, sorted by bytes), a large one in place of the small
ones at 200,000 words; a phrase's pair is copied from the runs into a list of its own,
all runs looked up in step. `MINIDB_FTS_PAIRS=lazy`: no run before phrases have asked
for half of its cost. bench keyword / hybrid, three runs in turn: before 0.018 / 0.013,
main 0.037-0.050 / 0.057-0.064, this 0.016-0.020 / 0.013-0.020 s. Full run 6388/6388,
quick checking run 1820/1820, `tools/probe_fts_change.py` with run sizes 100 to 30,000
words (also the checking build and --file): 0 differ; `./build.sh threads` with 3,600
searches side by side: no report. The load takes about 60 ms more than main's (of 510;
7c6c3d3: 755). Next: the gate with runs and lazy, clang, the write-up; then the runs of
a load on the second core, which is idle while rows are loaded.
2026-12-24 12:35 CET: found the regression above while looking for the next experiment
(numbers above; `tools/fts_pairs_ab.py` repeats the one-process table).
