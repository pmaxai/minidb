# Proposal: vector_index tree
Status: in progress
Checked at: - (branch started from main at ee60b3e; the exact search is done, the searches below recall 1 are not)
Switch: MINIDB_IVF_GROUPS=0 switches the groups off (all ivf methods and the automatic clusters; =N: the least number of lists, default 256); asks to become the default: yes, when the searches below recall 1 use them too

## Idea
Every index search begins with a pass over all lists: the query times
every list's centroid (exact search: 8-bit centroids with rigorous error
bounds, ivf_center_bounds) or every list's mean (below recall 1:
ivf_est_begin), 768 KB at 1M rows, then arrays of nlist numbers. In a
bench block that pass is 23-32 us of a 137-164 us search below recall 1
(measured with an event log, see exp/statements-batched "Idea"), about
70k cycles of an exact one, and it is what every search reads whatever
the query: it has to come back into the second-level cache after every
pause.

A level above the lists: groups of lists whose centroids lie together
(the bench's 2000 lists are 300 clusters of 6-7 lists: lists of one
cluster are 0.19-0.25 apart as L2 distances of unit vectors, clusters
1.41). A search scores the groups, and the lists of a group only when the
group can matter.

Tried before as "groups for the centroid pass" (exp/vector_index-groups,
dropped): the 44 coarse groups of the build, a bound taken before any row
was read. Measured here why that cannot work, and what does (scratch
build, 1M bench data, 500 exact searches, groups by "leader" clustering:
a list joins the nearest group leader within tau, else it leads a new
group; tau = 1.0 / 1.5 / 2.5 x the median distance to the 4th nearest
centroid (0.248) gives 875 / 484 / 300 groups; a group's radius R = the
largest (distance leader - centroid + list radius), mean 0.43 / 0.49 /
0.70):
- with the bound the exact search has before reading rows (u, the least
  "distance to a centroid + its k-th member's r", about 0.80 here): 280-303
  groups can still matter, with 1363-1922 of the 2000 lists. List radius
  (0.42-0.5) + distance to the leader + u is as much as the distance
  between clusters. (The list bounds alone leave 40.7 lists.)
- with the k-th distance the search ends with (what a walk that opens
  groups only when their bound is reached sees): 2.5 / 2.8 / 16 groups
  with 6.3 / 13.6 / 141 lists, against 6.3 lists read today. So 875 + 6
  or 484 + 14 products instead of 2000. With WHERE cat = 7 (1%), tau 1.5:
  6.9 groups, 34.8 lists.
So the groups must be opened on the way, by the bound of the walk, not
chosen before it.

Three approaches for the pass:
- (A) **groups opened by the walk** (this proposal): the heap of the exact
  walk holds groups and lists; a group's bound is |q - g| - R (triangle
  inequality: below every bound of its lists, so the proof of the exact
  search stays); popping a group scores its lists and pushes them. Below
  recall 1 (ivf_est.c): a list's numbers (mid, isd, key, left, near) are
  made when its group is opened; a group not opened counts with a lower
  bound of its lists' `mid` in `within`, and is opened when that bound
  could add to the rows expected or when its best possible key is the
  next. Expected: the pass 4 times shorter for every target and filter
  (15 benchmarks), 10-15% of a search. Weaknesses: the far-query checks
  (annulus_rows, "doubt") need the rows of groups not opened as an upper
  bound; data without clusters gains nothing (every group is opened: the
  pass costs groups + lists).
- (B) the means in 4 bits (PROGRESS "Next"): half the bytes, the pass
  maybe 40% shorter, looser estimates. Simple; a smaller gain.
- (C, unusual) the pass for all waiting searches at once as one matrix
  product on AMX tiles (approach B of "statements: waiting SELECTs on all
  cores"): the centroids are read once for 50 queries. Needs the queries'
  vectors before their statements run: much plumbing between pipeline and
  index, nothing for a single search.
Not this pass, but the same searches (unfiltered, below recall 1): the
1-bit scan at 25 cycles a row could read the signs as 4-bit groups through
a table of the query's 16 partial sums per group (pshufb over 64 rows of a
block laid out by columns; exact in the query, no bit planes).

## Results (2026-12-23, 2 cores, Intel(R) Xeon(R) Processor @ 2.10GHz (model 207), 1M x 384 bench data)
Only the exact search so far (recall target 1, and the scans through the
automatic clusters).
Engine alone, 420 searches, each query once, one thread, CPU per search
(MINIDB_VTIME=1), groups off -> on, identical answers:
| Search | without groups | with groups |
|---|---|---|
| exact, no filter | 190.5 us | 169.2 us |
| exact, WHERE cat = 7 (1%) | 87.5 us | 40.1 us (38.8 after the last change) |
Products of a search: 357-386 with groups (less: the count includes the
calibration's searches) + 7.9 with lists, against 2000.
tests/bench.py, 5 runs each (groups off, then on, in every round;
medians, ms): vec1m_exact 8.6 -> 7.3, exact_f10 7.8 -> 5.1, exact_f1 5.2
-> 3.1, exact_f01 3.9 -> 3.6, vec1m_scan 8.7 -> 7.5, vec_exact 1.7 -> 1.7;
vec1m_build 81.4 -> 84.7, vec_index_build 45.7 -> 42.3, vec_index_insert
48.3 -> 42.4.
In the same runs the searches below recall 1, whose code does not use the
groups yet, came out slower: vec1m_r95 6.1 -> 7.3, r99 6.6 -> 7.3,
vec_index_query 7.4 -> 8.6, vec_filter50 3.9 -> 5.5, vec_filter1 5.2 ->
6.2, hybrid 13.0 -> 14.4 (the _f10 ones equal, r95_f1 faster). Engine
alone, 4820 r95 searches, CPU per search: with the groups made before the
lists 108-114 us without against 117-144 with, in 6 alternations; with
the groups made after the lists (as now) medians of 6 alternations 120.7
against 130.4, best 110.3 against 111.5. Noise is 20% between runs here,
so this is not settled: see "Risks".
The bench again in alternating order, 8 runs each (14:15-14:25 CET,
medians, ms): vec1m_exact 9.1 -> 6.95 (x1.31), exact_f10 6.4 -> 4.85
(x1.32), exact_f1 5.05 -> 3.1 (x1.63), exact_f01 3.55 -> 3.55, vec1m_scan
8.8 -> 7.35 (x1.20); the searches below recall 1 at 1M x0.89-1.09 (r95
5.35 -> 5.1, r99 6.05 -> 6.2, r95_f1 4.6 -> 5.15, r99_f10 5.8 -> 5.3),
vec_index_query 7.1 -> 7.1, vec_filter1 4.4 -> 4.45, hybrid 13.7 -> 13.1,
builds equal; but vec_filter50 3.65 -> 4.7 (x0.78) again. That search
(200,000 rows, WHERE cat < 50) goes the way below recall 1 and uses no
groups; engine alone, 1020 searches each query once, CPU per search, three
processes each: 57.6 / 55.3 / 57.9 us without groups, 77.8 / 69.4 / 54.0
with them (identical answers): the same code is a third slower in some
processes when the groups' memory was allocated before the estimate's.
Command to repeat them: `MINIDB_IVF_GROUPS=0 python3 tests/bench.py --only "vec1m*,vec_exact,vec_index_build,vec_index_query,vec_filter50,vec_filter1,vec_index_insert,hybrid"` and the same without the variable, in turn.

## Tests
tools/probe_vec_index.py --method ivf / ivf_rank and --area vector_scan
--method clusters, tools/probe_vec_topk.py, all with MINIDB_IVF_GROUPS=8
(groups for small indexes): 0 differ (several seeds; one on the checking
build). 1M: the answers of 420 exact searches without and with a filter
are the same with groups on and off. tools/gate.sh with the groups on:
see the log. Not yet: the gate with them off, the race detector, the
other compilers, a unit test for ivf_groups.c, probe_recall.

## Changes
- src/ivf_groups.c (new), ivf_int.h (Ivf.groups, the group functions,
  ivf_raise tells the group), ivf.c (made at the end of ivf_build, freed),
  ivf_file.c (made again after loading).
- src/ivf_search.c: the exact walk with groups in its order (group_order,
  open_group, flatten, ord_push; annulus_rows counts a group whole).
- src/vindex.c: MINIDB_VTIME prints the products with groups and lists.
Nothing in the file format, build.sh, tests/ or the core types.

## Risks and open points
- **Some searches below recall 1 are slower in some processes although
  their code is the same** (numbers under "Results": at 1M within the
  noise in 8 alternating runs, at 200,000 rows with a 50% filter x0.78 in
  the bench and 54-78 us against 55-58 in the engine alone). It is where
  memory lies: the groups are allocated after the lists and before the
  estimate's tables (ivf_est_make) and the calibration, and what comes
  after them moves. A guess at the cause, not shown yet: two buffers of
  the walk that lie a multiple of 4096 bytes apart (a load then looks to
  the processor as if it read what a store just wrote, and waits), with
  malloc deciding that distance. Not from this branch as such: without groups the same
  searches take 110-158 us between processes (r95, 1M). To do first in the
  next run: find the pair (a scratch build that allocates a block of
  0-4032 bytes in steps of 64 before ivf_est_make, CPU per search against
  the size), then give those buffers a fixed place relative to each other
  (one allocation, or an offset by a cache line), which would help main
  as well; until then the groups' arrays could come from mem_alloc
  (pages of their own), so that they move nothing.
- The plan for the searches below recall 1 (step 3), worked out but not
  built: in ivf_est_begin the per-list arrays (mid, isd, key, left, near)
  start as "no rows" (key INFINITY, left 0) and are filled for a group's
  lists when it is opened, with the same 8-bit products as now (the same
  numbers: identical answers can be checked). A closed group g has, from
  the product with its centre G (the mean of its lists' *means*, relative
  to ix->from, in 8 bits with its error bound) and per group minOFF, the
  largest |mean - G| (rho), minISD and maxSD: mid >= qq + minOFF - 2 (q.G +
  err + |q| rho), key >= that - 2.5 sv maxSD. Before ivf_est_next takes
  the least key: open every closed group whose key bound is below it.
  Before ivf_est_enough and ivf_est_rows sum the rows expected within D:
  open every closed group whose z bound ((mid bound - D) x minISD / sv) is
  below the first z from which the tail tables are all zero (if the tables
  never reach zero: no groups for the estimate); with D unknown
  (scan_better at the start, filters keeping under 2%) open all. `spread`
  needs the products with the means of its 256 sample rows' lists: score
  those lists always at first (identical numbers), later keep the sample
  relative to its lists' means (one product a row, no list). Upkeep: rho
  and the per-group numbers after ivf_est_added / ivf_est_lists. Expected
  products for an r95 search: groups (~360) + sample lists (256) + sample
  rows (256) + ~8, against 2000 + 256.
- The estimate (ivf_est.c) reckons with every list in `within` and
  `ivf_est_rows`; with groups not opened it must stay on the safe side
  (never fewer rows expected than with all lists), or recall falls.
  tools/probe_recall.py and tools/vec_recall.py are the judges.
- `spread` (ivf_est.c) needs the products with the means of the lists of
  its 256 sample rows: either those lists are always scored (13% of the
  pass stays), or the sample keeps the rows relative to their means.
- Upkeep: a list's radius grows with new rows (ivf_raise): the group's R
  must follow (R >= distance to the leader + radius, kept per list).
- Groups cost a build step (leader clustering of nlist centroids: nlist x
  groups products, ~0.2 s at 2000 lists if done naively; the coarse
  groups of the build can narrow it) and are not in the file: made again
  after loading, or stored (a file format change: to be avoided).

## Log (newest first)
2026-12-23 18:10 UTC (another run, another machine: Xeon @ 2.80GHz, model
85, AVX-512 VNNI, no AMX tiles; "Results" above are from the first
machine and not yet redone): on this machine the branch as it was made
vec1m_exact and vec1m_scan 3-4 times slower (0.06-0.10 s against 0.015-0.02):
without tiles 237 of the 1M rows are placed far from their centroids
(exp/vector_index-place has the cause and the cure, merged in here), 61
lists get radii above 1.0, their groups a bound of 0, the walk began with
those lists, and its count of the rows that may still matter (groups
whole) sent 4 of 50 searches to the scan. Changed: (1) of equal bounds the
nearest centre comes first (ord_less: also without groups); (2) when the
walk has to count, the groups within the k-th distance are opened first
(open_within; the pass over all lists if they hold over a quarter of
them), and the rows are counted by lists only; (3) the far rows are gone
with exp/vector_index-place. With the old placement (MINIDB_IVF_PLACE=fast)
no search goes to the scan any more. (4) Step 3 built: the searches below
recall 1 go by groups (src/ivf_est_groups.c: bounds of key and z per
group, groups opened when the search cannot do without; ivf_bytes_dots_at;
the sample lists' means side by side), answers identical to the search
without groups in 2,800 searches (r95, r99, filters 10% and 1%, 1M bench
rows). (5) MINIDB_IVF_GROUPS=ab with MINIDB_VTIME: both ways in one process,
timed apart (between processes the same code differs by 20-40% here).
Engine alone, CPU per search, exact: 571-588 -> 342-402 us, WHERE cat < 10
494-500 -> 146-176, cat = 7 375-460 -> 88-124 (separate processes); below
recall 1 in one process: r95 337 -> 318 us, r99 469 -> 457, r95 with 10%
334 -> 304. Where the estimate's time goes (cycles per r95 search here):
the pass over all means 118-160k of 940k, with groups 33k + 49k for the
groups. Next: the loops over all lists (least key, rows within, 2000
table lookups a time) only over the blocks of opened groups; the groups'
"nothing within D" as one number per group; then gate both ways, the
race detector, tools/probe_recall.py, a unit test, the bench, and this
file's "Results" redone on this machine.
2026-12-23 14:30 CET: the bench in alternating order (8 runs): exact
searches x1.2-1.6, the others at 1M unchanged, vec_filter50 x0.78: memory
placement (see "Risks", first point: to do first). End of this run.
2026-12-23 14:10 CET: groups made after the lists are filled (end of
ivf_build, after loading); bench A/B and the open question about the
searches below recall 1 (see "Results" and "Risks"); tools/gate.sh ok with
the groups on (6388/6388, checking quick run 1820/1820). Next: settle that
question first (alternating order, more rounds), then step 3 as planned
under "Risks", then the gate with the groups off, the race detector, a
unit test, probe_recall, hybrid and inserts.
2026-12-23 13:40 CET: steps 1 and 2 done: src/ivf_groups.c (leader
clustering inside the coarse groups, tau = 3 x the median distance of a
list to its nearest list; no groups unless the middle group's lists lie
within a quarter of the way to the next group, and none with fewer than
256 lists; the group's radius follows ivf_raise) and the exact search with
groups in its order (ivf_search.c: group_order, open_group; when the walk
must count the rows that may still matter and the groups not opened are
too many to tell, it goes on without groups: flatten; 64 searches most of
which scored nearly all lists anyway switch the groups off for the next
1024). MINIDB_IVF_GROUPS=0 switches them off, =N sets the least number of
lists (tests: 8). Engine alone, 1M bench rows, 420 exact searches each
query once, CPU per search (MINIDB_VTIME): 190.5 -> 169.2 us, with WHERE
cat = 7 87.5 -> 40.1 us (without groups every list went into the order,
2000 square roots and a heap of 2000); identical answers. 20,000 rows
(two lists a cluster): no groups, the same time; 150,000: within the
noise. tools/probe_vec_index.py (ivf, ivf_rank, vector_scan clusters) and
probe_vec_topk.py with MINIDB_IVF_GROUPS=8: 0 differ, also one seed on the
checking build. MINIDB_VTIME prints the products with groups and lists.
Next: (3) ivf_est_begin by groups (the searches below recall 1: 8 of the
12 vec1m benchmarks), (4) the bench A/B, hybrid's far queries, inserts,
the gate with groups on and off.
2026-12-23 12:55 CET: branch and this file, after the scratch counts
above. Next, in this order: (1) the groups (leader clustering at build
and after load; group centre = mean of its lists' centroids, R per group,
kept up by ivf_raise) in a new file src/ivf_groups.c with a unit test;
(2) the exact search (ivf_search.c) with groups in its heap, identical
answers against the search without (tools/probe_vec_index.py,
probe_recall.py at target 1, 400 queries with and without filters), phase
times before and after; (3) ivf_est_begin by groups; (4) far queries
(the bench's hybrid: its searches must not get slower) and inserts
(vec_index_insert).
