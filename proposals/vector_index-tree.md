# Proposal: vector_index tree
Status: in progress
Checked at: - (branch started from main at ee60b3e; no code yet)
Switch: not decided (a setting of the ivf methods, or a method `ivf_tree`); asks to become the default: not decided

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

## Results (date, machine: nproc and CPU model, data size)
None yet (only the scratch counts above: 2026-12-23, 2 cores Xeon 2.10
GHz, 1M x 384 bench data).

## Tests
None yet.

## Changes
None yet.

## Risks and open points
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
