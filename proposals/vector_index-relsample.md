# Proposal: vector_index relsample
Status: ready
Checked at: f162e25 (merged with main at fc23d6a)
Switch: MINIDB_IVF_SAMPLE=lists gives the sample as it was (default: rel; ab with MINIDB_VTIME: every other search the old way, timed apart); asks to become the default: yes (it is one on this branch)

## Idea
PROGRESS.md "Next" 1 and EXPERIMENTS.md "Ideas" (what a search reads every
time). A search below recall 1 needs the query's spread v before anything
else (ivf_est.c): over 256 sample rows x of all lists, the mean of z^2 with
z = (OFF - |x|^2 - 2 q.m + 2 q.x) * ISD, m the mean of the row's list. So
two products per sample row: with the row (256 x 384 bytes side by side)
and with its list's mean. Without groups the second is there anyway (the
pass over all means). With groups (ivf_est_groups.c, merged 2026-12-23)
it is what is left of that pass: the means of the sample's ~238 lists, 91
KB kept side by side, and at 200,000 rows (894 lists, 311 groups, 250
sample lists) more than the groups save, so that searches below recall 1
there go without groups.

q.x - q.m = q.(x - m): the sample is kept relative to its lists' means
(IvfEst.rel, in 8 bits rel8; made with the estimate, a row redone when
its list's mean moves: ivf_est_added). One product per sample row, no
sample lists, and the estimate goes by groups wherever groups and 64
lists are under half the lists: also at 200,000 rows. The number differs
from before only by rounding (one 8-bit product of a shorter vector for
the difference of two): none of 2,800 answers changed.

Approaches thought of:
- (A, this one) the sample relative to the means. The same statistic.
- (B) fewer sample rows (128 or 64): halves the sample again, but v is a
  mean of squares over the sample: its error goes from 9% to 12-18%, and
  with it how soon searches stop. Not tried.
- (C, unusual) no sample per query: v from the query's products with the
  first few principal directions of the rows' scatter around their means
  (16 products instead of 256). Another statistic (pooled over lists, no
  list's own width): the tails and the targets would have to be measured
  again. Not tried.

## Results (2026-12-23, 2 cores, Intel(R) Xeon(R) Processor @ 2.80GHz, model 85: AVX-512 VNNI, no AMX; bench data)
Both ways in one process (`python3 tools/groups_ab.py --sample -n 3 …`:
MINIDB_IVF_SAMPLE=ab, every query once each way, the engine alone, one
thread, thread CPU time per search in microseconds; three processes of
400 queries; groups as by default in both):
| Search | sample and lists, as main (3 processes) | sample relative | medians | |
|---|---|---|---|---|
| 1M rows, r95 | 318 358 486 | 308 359 476 | 358.5 -> 359.4 | x1.00 |
| 1M, r99 | 374 488 514 | 368 481 503 | 487.8 -> 480.7 | x1.02 |
| 1M, r95, cat < 10 | 173 250 196 | 167 242 189 | 195.9 -> 189.1 | x1.04 |
| 1M, r99, cat < 10 | 185 203 218 | 180 200 213 | 203.2 -> 200.0 | x1.02 |
| 200,000 rows, r95 | 138 144 149 | 135 140 148 | 144.3 -> 139.8 | x1.03 |
| 200,000, r95, cat < 50 | 130 140 152 | 128 135 142 | 140.3 -> 135.1 | x1.04 |
| 200,000, r95, cat < 10 | 64 65 75 | 57 58 71 | 64.6 -> 57.9 | x1.12 |
| 200,000, r99 | 124 132 171 | 119 126 165 | 131.8 -> 126.0 | x1.05 |
(--parts "0.95:,0.99:,0.95:_f10,0.99:_f10" and, with --rows 200000,
"0.95:,0.95:_f50,0.95:_f10,0.99:".) 23 of the 24 pairs of numbers from one
process are faster with the relative sample, one is equal. At 200,000
rows the searches now go by groups: 311 centres and 3-6 lists instead of
894 lists.
Answers: 1M bench rows, 400 queries each of r95, r99, r95 and r99 with
cat < 10 and cat = 7 (2,800 searches): the same byte for byte with
MINIDB_IVF_SAMPLE=lists and without the variable; and with and without
groups (MINIDB_IVF_GROUPS=0) in the new mode.
tests/bench.py once: vec_index_query recall 0.980, vec_filter50 1.000,
vec_filter1 0.994, vec1m_r95 0.976, vec1m_r99 0.994 (as before).

## Tests
At f162e25:
- tools/gate.sh ok with the default (6388/6388, checking quick run
  1820/1820, gate_probes.sh included). With MINIDB_IVF_SAMPLE=lists the full
  run 6388/6388 and every other step ok, except that the gate's run of
  main's gate_probes.sh stopped at a crash that main has too (below);
  gate_probes.sh again (another seed), tools/sql_regress.sh and tests/run.py
  --check --quick with MINIDB_IVF_SAMPLE=lists: ok. At 1a94b1f (before the
  merge of fc23d6a) the gate was ok both ways.
- `CC=clang ./build.sh` ok; tools/macos.sh ok; tools/warnings.sh on the
  eight sources of ivf*.c and vindex.c that this and the two merged
  proposals touch: no warnings. No gcc-12 here.
- tools/probe_groups.py (answers with groups = without, exact ones = the
  scan's; rows inserted afterwards): ok, also on ./minidb-check, there also
  with MINIDB_IVF_SAMPLE=ab and --metric l2, and on the portable build under
  valgrind (the float kernels: IvfEst.rel without rel8): no error.
- tests/run.py --check --quick with MINIDB_IVF_GROUPS=8: 1820/1820.
- tools/probe_recall.py --rounds 30 with MINIDB_IVF_GROUPS=8: ivf_est 0 of
  360 groups below the target with either sample; ivf_rank 6 below with
  either (the six that main has: seeds 20, 23, 30).
- The upkeep, in a scratch build that compared after every
  ivf_est_added: the relative sample is vec - mean for all rows (97 calls
  in tools/probe_groups.py and three rounds of tools/probe_recall.py; 236
  of 256 sample rows redone after 600 inserts; worst difference 2.4e-7).

**Seen on the way, in main (not from this branch; for the main agent): a
crash.** `python3 tools/probe_cold_ends.py --rounds 8 --seed 63951` ends
with "exit -11" on main at fc23d6a (and here, with either sample), at its
seed 63953: `SELECT max(name) FROM t WHERE url IN ('https://example.com/item/15',
… 9 addresses …) AND r < (0 + 35 * 2.220446049250313e-16)` on a table still
in the file. ./minidb-check: heap-use-after-free in in_set_probe
(src/inset.c:118) from eval_in, where_ok (collect.c:295), group_rows
(groupscan.c:88); the memory was freed by arena_free in first_passing
(src/cold_index.c:265, from passing_by_order, cold_by_index, cold_find_need):
the IN list's set is made while first_passing tests rows with an arena of
its own, stays on the expression, and is read again by the query after
that arena is gone.

## Changes
- src/ivf_est.h: IvfEst.rel, rel8; EstGroups.lists_too.
- src/ivf_est_make.c: sample_rel (made with the estimate, redone for the
  sample rows of lists whose means moved), ivf_sample_mode (the switch).
- src/ivf_est.c: spread_rel; ivf_est_begin multiplies with rel8 (or rel)
  and, with groups, with no list's mean before a group is opened.
- src/ivf_est_groups.c: the sample's lists (slist, smean8, spos) only for
  MINIDB_IVF_SAMPLE=lists or ab; groups for the estimate where groups + 64
  are under half the lists (before: groups + sample lists + 64).
- src/vindex.c, ivf_search.c, ivf_int.h: MINIDB_IVF_SAMPLE=ab (as
  MINIDB_IVF_GROUPS=ab). tools/groups_ab.py --sample.
Nothing in the file format (an estimate read from a file has no rel and
takes the two products, as before; the search in a file that was not
read has no groups anyway), build.sh, tests/ or the core types.

## Risks and open points
- v changes in its last digits for every search below recall 1 in
  memory, with or without groups. No answer of the 2,800 changed, and
  tools/probe_recall.py gives the same groups below target both ways (see
  the log); other data could show single answers that differ.
- Memory: 393 KB per index for the relative sample in floats (kept for
  the upkeep and for processors without the 8-bit kernel) and 98 KB in 8
  bits; the sample lists' 91 KB are no longer made.
- Small gains (1-5%, 12% in one case): one product of two is saved at 1M
  rows, the pass over 894 means at 200,000.

## Log (newest first)
2026-12-23 22:25 UTC: main merged (fc23d6a), the gate both ways, clang,
macos.sh, warnings.sh: ready at f162e25. A crash of main found by its own
probe on the way: see "Tests".
2026-12-23 21:30 UTC: branch from main at ee19140 (the groups merged
there); built and measured (above).
