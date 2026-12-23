# Proposal: vector_index tree
Status: ready
Checked at: 298ae46 (merged with main at 51de16b, and with exp/vector_index-place at 96f32e1)
Switch: MINIDB_IVF_GROUPS=0 switches the groups off (all ivf methods and the automatic clusters); on, or no variable: groups for indexes of 256 lists or more; =N: for N lists or more (tests on small indexes); =ab with MINIDB_VTIME: every other search without them, timed apart. Asks to become the default: yes (it is on this branch)

Needs exp/vector_index-place (merged in here; ready by itself): without
it, on processors without AMX tiles, lists get radii that no group bound
survives (see the log, 2026-12-23 17:50 UTC).

## Idea
Every index search begins with a pass over all lists: the query times
every list's centroid (exact search: 8-bit centroids with rigorous error
bounds) or every list's mean (below recall 1: ivf_est_begin), 768 KB at
1M rows, then arrays of nlist numbers. It is what every search reads
whatever the query, and it has to come back into the second-level cache
after every search (measured here: 118-160k of the 940k cycles of an r95
search, 71 cycles a list where 10 would do from the cache).

A level above the lists: groups of lists whose centroids lie together
(src/ivf_groups.c: the bench's 2000 lists are 300 data clusters of 5-13
lists each, and come out as 331 groups). A search multiplies with the
groups' centres and with the lists of a group only when the group can
matter. Tried before as "groups for the centroid pass"
(exp/vector_index-groups, dropped): 44 coarse groups and a bound taken
before any row was read, which excludes nothing. What works is opening
groups on the way, by what the walk knows then:

**Exact search** (ivf_search.c): the walk's heap holds groups and lists; a
group's bound is |q - g| - R (R: the farthest row of its lists from the
centre; triangle inequality, so below every bound of its lists and the
proof of the exact search stays); a group that comes up is replaced by
its lists. Of equal bounds the nearest centre comes first (many lists and
groups have bound 0: the query is inside). When the walk has to count the
rows that may still matter (the test that sends far queries to the scan),
the groups within the k-th distance are opened first, or the pass over
all lists is made after all when they hold more than a quarter of them.

**Below recall 1** (ivf_est_groups.c; the estimate of ivf_est.c): a list
has five numbers there, made from the query's product with the mean of
its rows, used for "which list next" (the least key) and for "how many of
the nearest rows are expected in the lists not read" (a sum over all
lists through tail tables, by z = (mid - D) * isd). The lists of a group
share bounds for both from one product with the group's centre G: mid =
|q - m|^2 + E >= (|q - G| - rho)^2 + E_min, less what 8-bit products can
be off; key >= that - 2.5 sv * the largest sd; z >= (that - D) * the least
isd. A group is opened (its lists get their numbers: the same ones as
the pass gives them, by the same function and the same integer products)
only when the search cannot do without:
- the next list: while a group's key bound is not above the least key
  known. When the lists near the query are read and the next list is one
  of all the far ones, the bounds (0.6-0.9 for keys of 1.6 here) would
  open every group in turn: more than 4 at once, and the pass over all
  lists is made instead (4% of the r95 searches);
- the rows expected within D: until the groups not opened can hold next
  to nothing of them (a millionth of the least limit there is, by the
  largest tail at their z bound: one distance per group, worked out when
  the search begins);
- the rows a search will read (ivf_est_rows): the same, and no group may
  reach down to the lists that count there;
- a row the query was made from (kin_left): the groups near enough to
  count there.
Until then a group's lists stand in the query's arrays as lists read
do, and the loops of the estimate (least key, the sum, the row count) go
only over the blocks of 16 lists that hold a list of an opened group. So
the search reads the same lists and stops at the same place as without
groups: only a sum within a millionth of its limit could fall the other
way. Not for filters keeping under 2% (the walk asks at once for what
takes every list), nor where groups, sample lists and a few more are over
half the lists (the estimate then goes without: 200,000 bench rows).

What a search below recall 1 multiplies at 1M bench rows: 331 groups'
centres, the 256 sample rows and the means of their ~238 lists (the
spread needs them; kept side by side, 91 KB), and 7-14 lists of the
groups opened: 830 products in 320 KB against 2256 in 866 KB.

Other approaches for the same pass, not built: (B) the means in 4 bits
(half the bytes, looser estimates); (C, unusual) the pass for all waiting
searches at once as one matrix product (needs the queries' vectors before
their statements run). Left for later here: the sample rows relative to
their lists' means (one product a row instead of two: no sample lists at
all; changes the estimate's numbers slightly, also without groups), the
groups' centres relative to the index's `from` (one conversion of the
query instead of two).

## Results (2026-12-23, 2 cores, Intel(R) Xeon(R) Processor @ 2.80GHz, model 85: AVX-512 VNNI, no AMX; 1M x 384 bench data)
This machine's times differ by 20-40% between processes for the same
code, so the first table is the one to go by: both ways in ONE process
(MINIDB_IVF_GROUPS=ab, every query once with and once without groups, the
engine alone, one thread, thread CPU time per search in microseconds;
three processes, 400 queries each; `python3 tools/groups_ab.py -n 3 --parts
"0.95:,0.99:,1:,0.95:_f10,0.99:_f10,1:_f10,1:_f1"`, at 79c4918):
| Search | without groups (3 processes) | with groups | medians | |
|---|---|---|---|---|
| r95 | 422 460 361 | 388 420 335 | 422.1 -> 387.9 | x1.09 |
| r99 | 491 522 456 | 470 483 432 | 491.1 -> 470.5 | x1.04 |
| exact | 506 544 604 | 299 298 316 | 544.3 -> 298.6 | x1.82 |
| r95, cat < 10 | 233 224 267 | 203 193 236 | 232.7 -> 202.9 | x1.15 |
| r99, cat < 10 | 256 245 274 | 224 212 237 | 255.7 -> 224.4 | x1.14 |
| exact, cat < 10 | 404 490 382 | 156 169 149 | 403.9 -> 155.9 | x2.59 |
| exact, cat = 7 | 334 353 320 | 111 109 105 | 333.9 -> 108.7 | x3.07 |
Every process has every row faster with groups. Products per search:
331 groups' centres + 6.6 lists (exact), + 238 sample lists + 7 (r95,
cat < 10), + 128 (r99: 5% of its searches make the pass over all lists).

tests/bench.py, `python3 tools/method_ab.py ivf_groups 0 on -n 6 --only
"vec1m*,vec_exact,vec_index_build,vec_index_query,vec_filter50,vec_filter1,vec_index_insert,hybrid"`
(off and on in turn, 6 runs each; medians, best in brackets; seconds):
| Benchmark | groups off | groups on | |
|---|---|---|---|
| vec1m_exact | 0.0195 (0.0128) | 0.0118 (0.0087) | x1.66 |
| vec1m_exact_f10 | 0.0152 (0.0115) | 0.0078 (0.0066) | x1.94 |
| vec1m_exact_f1 | 0.0154 (0.0105) | 0.0058 (0.0052) | x2.66 |
| vec1m_exact_f01 | 0.0089 (0.0058) | 0.0070 (0.0055) | x1.26 |
| vec1m_r95 | 0.0144 (0.0123) | 0.0106 (0.0097) | x1.36 |
| vec1m_r95_f10 | 0.0109 (0.0077) | 0.0084 (0.0074) | x1.29 |
| vec1m_r99 | 0.0137 (0.0120) | 0.0149 (0.0114) | x0.92 |
| vec1m_r99_f10 | 0.0089 (0.0081) | 0.0100 (0.0075) | x0.89 |
| vec1m_scan | 0.0147 (0.0142) | 0.0143 (0.0099) | x1.02 |
| vec1m_build | 0.2246 (0.1975) | 0.1948 (0.1717) | x1.15 |
| vec1m_r95_f1, r95_f01, r99_f1, r99_f01 (no groups used: the same code both ways) | | | x1.07, x0.96, x0.75, x1.43 |
The last line is what the noise is: the same code, x0.75 to x1.43. r99 is
within it (best 0.0120 -> 0.0114, 0.0081 -> 0.0075; in one process
x1.04 and x1.14).
The benchmarks on 200,000 rows (894 lists: groups for exact searches
only) in that run: vec_index_query x0.83, vec_filter50 x0.74, vec_filter1
x0.95, vec_index_insert x0.93, hybrid x1.00, vec_exact x1.11,
vec_index_build x1.00. As their searches below recall 1 use no groups,
measured again with every batch sent 7 times (tools/bench_reps.py) and 10
runs each in turn (medians, best; milliseconds): vec_index_query 10 (9)
-> 10 (9), vec_filter50 6 (6) -> 6 (6), vec_filter1 7 (6) -> 7 (6),
hybrid 23 (22) -> 22.5 (21), vec_index_build 91.5 (84) -> 92.5 (86),
vec_exact 2 (1) -> 1 (1). So nothing there; the x0.74 was noise (the
earlier run's worry about where the groups' memory lies did not show).

The 1M benchmarks again with every batch sent 7 times and its median taken
(tools/bench_reps.py; groups off and on in turn, 6 processes each; medians
of the processes, best in brackets; milliseconds; at f882122):
| Benchmark | groups off | groups on | |
|---|---|---|---|
| vec1m_scan | 18.5 (13) | 14 (10) | x1.32 |
| vec1m_exact | 17 (13) | 14 (10) | x1.21 |
| vec1m_exact_f10 | 16.5 (12) | 9 (7) | x1.83 |
| vec1m_exact_f1 | 14.5 (10) | 7 (5) | x2.07 |
| vec1m_r95 | 15 (10) | 14 (10) | x1.07 |
| vec1m_r95_f10 | 11 (9) | 9 (8) | x1.22 |
| vec1m_r99 | 18 (17) | 16.5 (12) | x1.09 |
| vec1m_r99_f10 | 12 (8) | 10 (8) | x1.20 |
| vec1m_build | 219.5 (200) | 218 (202) | x1.01 |
| vec1m_r95_f1, r99_f1 (no groups used) | 10.5 (8), 11 (8) | 10.5 (8), 11 (8) | x1.00 |
| vec1m_r95_f01, r99_f01, exact_f01 (sub = 7: not searched by the index at all) | 8 (6), 7.5 (6), 8 (6) | 9 (7), 7 (6), 9 (7) | x0.89, x1.07, x0.89 |
(The bench prints whole milliseconds; the last line is the same code both
ways.) Against main's binary at 51de16b in turn, 8 runs each
(tools/ab.py), the 200,000-row benchmarks: vec_index_insert 0.0700
(0.0610) -> 0.0710 (0.0570), vec_index_query 0.0170 -> 0.0175,
vec_filter50 0.0100 -> 0.0100, vec_filter1 0.0120 -> 0.0100,
vec_index_build 0.1170 -> 0.1070, vec_exact 0.0065 -> 0.0050.

Other data: tests/bench.py --seed 1 … 12 (the hidden benchmarks' "other
queries and data"), the indexed vector benchmarks, this branch and main
at 51de16b: every benchmark ok for both in all 12; recall of this branch
(min, mean of the 12): vec1m_r95 0.964, 0.977; vec1m_r99 0.992, 0.997;
vec_index_query 0.961, 0.980; main's: 0.964, 0.977; 0.992, 0.998; 0.958,
0.977 (they differ only by the placement of exp/vector_index-place). At
0.992 for a target of 0.99, vec1m_r99 is two missed rows of 500 from
failing, with or without this branch.

Where the estimate's time goes (cycles per r95 search, rdtsc in a scratch
build, the engine alone): without groups the pass over the means 118-160k
(of 940k for the search), the lists' numbers 18-23k, least keys 5k, the
stop tests 21-23k (their sums 13-15k), the row count for "scan instead?"
18k. With groups, before the loops went by blocks: sample rows and lists
33k, groups' centres with their bounds and the first group 49k.

First machine (2 cores, Xeon @ 2.10GHz, model 207, AMX; earlier run, the
exact search only, at 43c6bea): bench in alternating order, 8 runs each
(medians, ms): vec1m_exact 9.1 -> 6.95 (x1.31), exact_f10 6.4 -> 4.85
(x1.32), exact_f1 5.05 -> 3.1 (x1.63), exact_f01 3.55 -> 3.55, vec1m_scan
8.8 -> 7.35 (x1.20). The searches below recall 1 were not built then.
Not measured with tiles since: please measure there (tools/groups_ab.py
says it in a minute).

## Tests
- Identical answers: 1M bench rows, 400 queries each, r95, r99, r95 and
  r99 with cat < 10 and cat = 7, exact with and without filters: the
  output with groups is the output without, byte for byte (2,800
  searches below recall 1, 1,600 exact).
- tools/probe_groups.py (new: clustered data, groups on small indexes,
  targets 0.95 / 0.99 / 1, filters, rows inserted afterwards; answers with
  groups = without, exact ones = the scan's): cosine, --far (queries far
  from every cluster), --metric l2: ok; on ./minidb-check: ok; on the
  portable build under valgrind (the float kernels; the query's arrays
  are not zeroed with groups): no error.
- unittests/test_ivf_groups.c (new): products with some rows = the pass's
  numbers; the least key over blocks = ivf_argmin's list.
- With MINIDB_IVF_GROUPS=8: tools/probe_vec_index.py --method ivf /
  ivf_rank / ivf_est and --area vector_scan --method clusters: 0 differ;
  tools/probe_vec_topk.py: 600 queries, 0 differ; tests/run.py --check
  --quick 1820/1820.
- tools/probe_recall.py --rounds 30: ivf_est 0 of 360 groups below the
  target, with groups (=8) and without; ivf_rank 6 of 360 below, the same
  six with groups, without, and on main at 3259530 (see
  proposals/vector_index-place.md "Seen on the way": on this processor).
- At 298ae46: tools/gate.sh ok with groups on (the default) and with
  MINIDB_IVF_GROUPS=0 (6388/6388, checking quick run 1820/1820, both);
  with MINIDB_IVF_GROUPS=8 (groups on every index of 8 lists or more) the
  full run 6388/6388, and the gate's other steps ok except that its first
  run of main's gate_probes.sh failed with seed 56886 in `./minidb
  probe_cold.py --rounds 12` (its seed 56889, batch 17: `SELECT rowid, t
  FROM a WHERE id BETWEEN 6668.5 AND 11669 AND n > 400 ORDER BY n DESC`
  gives rows of equal n in another order from the file than from memory:
  no vectors in it, and the same with MINIDB_IVF_GROUPS=0 and without the
  variable: for the main agent); gate_probes.sh again (another seed),
  tools/sql_regress.sh and tests/run.py --check --quick with =8: ok.
  `CC=clang ./build.sh` ok (clang 18; no gcc-12 here, gcc 13.3).
- At 15cf7ce (before the last merge of main; the gate was ok there three
  ways too): ./build.sh threads with tools/probe_server.py --clients 6
  --seconds 25, groups on and =8: 0 problems; tools/probe_groups.py on
  ./minidb-threads with statements side by side (the estimate by groups
  on two threads): no report; tools/arm64.sh (ARM64 compiles without a
  warning, the NEON model build passes the quick tests), also with =8:
  1820/1820. `./build.sh unit`: test_ivf_groups ok (test_mat8 fails on
  this processor, on main too: proposals/vector_index-place.md).

## Changes
- src/ivf_groups.c (new): the groups (leader clustering inside the coarse
  groups, centre and radius per group, kept up by ivf_raise; none unless
  the lists are clusters), whether they pay (judged apart for exact and
  estimated searches), the switch.
- src/ivf_est_groups.c (new): what the estimate knows per group (kept up
  by ivf_est_added and ivf_est_lists), and a query by groups.
- src/ivf_search.c: the exact walk with groups in its order (group_order,
  open_group, open_within, flatten), ord_less (ties by the centre's
  distance: also without groups), bound_rows before annulus_rows.
- src/ivf_est.c, ivf_est.h: est_numbers and est_fill_all (the lists'
  numbers by one function), est_least_key and the loops by blocks,
  ivf_est_enough / ivf_est_rows with groups; ivf_est_begin takes the
  index and the query as the index sees it (ivf_walk.c, ivf_file.c).
- src/ivf_bytes.c: ivf_bytes_dots_at (products with some rows),
  ivf_bytes_copy. src/ivf_est_make.c: the hooks. src/ivf.c, ivf_file.c:
  groups made at the end of ivf_build and after loading. src/ivf_int.h.
- src/vindex.c: MINIDB_VTIME prints the products with groups and lists;
  MINIDB_IVF_GROUPS=ab.
- tools/probe_groups.py, tools/groups_ab.py, unittests/test_ivf_groups.c (new).
Nothing in the file format (the groups are made again after loading),
build.sh, tests/ or the core types.

## Risks and open points
- Data without clusters, or with one list per cluster: no groups are made
  (ivf_groups.c: the middle group's lists must lie within a quarter of the
  way to the next group), nothing changes. Clusters of other shapes than
  the bench's were only tried in tools/probe_groups.py and
  tools/probe_recall.py (answers, not times).
- Queries far from every cluster (the bench's hybrid): every group may
  matter. Exact: the walk makes the pass over all lists when it has to
  count (after 4 lists), and after 64 searches most of which did, the
  next 1024 go without groups; below recall 1 the same by the pass over
  all lists. Such a search pays the groups' centres on top (331 of 2000
  products). hybrid: 23 -> 22.5 ms here.
- "Identical" rests on the tails falling with z (a group's bound uses the
  largest tail at its z bound; ivf_est_make.c tail_from makes them fall)
  and on a millionth of the limit being nothing.
- 200,000-row indexes get nothing below recall 1 (the sample's lists are
  a quarter of all lists there). With the sample kept relative to its
  lists' means (see "Idea", last paragraph) they would.
- Memory: per index the groups' centres in floats and 8 bits (630 KB at
  1M rows) and the sample lists' means again (91 KB).
- Not measured on a processor with AMX tiles since the first run (the
  exact search only, then): tools/groups_ab.py there.

## Log (newest first)
2026-12-23 19:25 UTC: second run, on another machine (no AMX tiles).
What was done, in order:
- On this machine the branch as it stood made vec1m_exact and vec1m_scan
  3-4 times slower (0.06-0.10 s against 0.015-0.02): without tiles 237 of
  the 1M rows are placed far from their centroids (the cause and the cure:
  exp/vector_index-place, merged in here), 61 lists get radii above 1.0,
  their groups a bound of 0, the walk began with those lists, and its
  count of the rows that may still matter (groups whole) sent 4 of 50
  searches to the scan. Changed in the walk: ties by the centre's
  distance; the groups within the k-th distance opened before counting;
  rows counted by lists only. With the old placement
  (MINIDB_IVF_PLACE=fast) no search goes to the scan any more (exact 530
  -> 471 us, with cat < 10 558 -> 345, the poisoned groups opened: 346-381
  lists scored instead of 7).
- Step 3 (the searches below recall 1) built as planned, then changed
  where measurements said so: a fixed "20 standard deviations" opened
  60-90 groups a search (wide groups), the bound by tails opens none; the
  kin test needed its own rule; `next` after the last near list opened
  300 groups one by one (1.2M cycles: the walk skips a stop test there by
  its `look` schedule and reads one far list, also without groups), now
  the pass over all lists; groups were judged together and the searches
  with cat = 7 (which need every list) switched them off for exact
  searches too, now apart, and such filters do not try; the loops over
  2000 lists by blocks; no zeroing of the query's arrays.
  r95 in one process: x0.95 (first version) -> x1.00 -> x1.06 -> x1.09.
- MINIDB_IVF_GROUPS=ab, tools/groups_ab.py, tools/probe_groups.py, the unit
  test, valgrind on the portable build.
- The gate three ways at 15cf7ce and again at 298ae46 (main had moved by
  three commits, one of them in vindex.c and ivf_sync.c: merged without
  conflicts; answers with and without groups compared again: identical),
  clang, the race detector, the ARM64 check. Ready at 298ae46 (20:25 UTC).
Next, if the proposal comes back or for a later one: the sample rows
relative to their lists' means (then the estimate by groups also at
200,000 rows), the groups' centres relative to `from`.
2026-12-23 14:30 CET (first run): the bench in alternating order (8
runs): exact searches x1.2-1.6, the others at 1M unchanged, vec_filter50
x0.78: thought to be memory placement (not confirmed in the second run:
with repeated batches and 10 runs each the 200,000-row benchmarks are
equal).
2026-12-23 12:55-14:10 CET (first run): the groups (ivf_groups.c) and the
exact search with groups in its order; counted first why a bound before
the walk cannot work (with the first upper bound of the k-th distance
280-303 of the groups can still matter, with the k-th distance the search
ends with 2.5-2.8 groups).
