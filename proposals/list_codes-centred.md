# Proposal: list_codes centred
Status: in progress
Checked at: - (branched from main f5aecbb)
Switch: MINIDB_LIST_CODES=centred; asks to become the default: not yet known

## Idea
An exact search with the index (`PRAGMA vector_recall = 1`, and every search
without an index over a bulk load's clusters) reads the int8 copy of every row of
the query's data cluster: 3,320 bounds and 157 exact distances a query at 1M rows
(counted on main f5aecbb), 165 us of processor time, of which two thirds are the
pass over 1.27 MB of copies and a quarter the exact distances. Nothing tried so
far splits the cluster (EXPERIMENTS "exact search: …" of 2026-12-22), so the gain
must come from a closer bound and from fewer bytes a row.

The bound of a row is `a ± |e|`, where `e` is what its codes miss (Cauchy-Schwarz:
as if `e` pointed at the query). But a query near a list spends most of its length
along the list's centroid (cosine 0.79 on the bench's data), and how much of `e`
lies along the centroid is known when the codes are made. With `t = e·ĉ` stored
per row and `α = q·ĉ` per list and query:

    q·e = α t ± sqrt(1 − α²) · sqrt(|e|² − t²)

which is as rigorous, and half as wide where the query is near the centroid.

Approaches considered (area `list_codes`: how a list keeps its members' codes for
bounds that are certain):
1. **centred** (this branch, first): the codes as now, the bound centred as
   above. 4 bytes more a row, the rows' vectors read once more when the copies are
   made. Expected: half the exact distances; the pass itself stays.
2. **planes** (next, same branch or its own): the row's difference to its
   centroid in 8 bits, stored as two planes of 4 bits. The first plane alone
   (192 bytes a row) with the centred bound drops 73% of the rows; the second
   is read for the rest. Expected: 44% fewer cache lines a query. Weakness: the
   copies can no longer be copied from the column's int8 copy; two kernels more.
3. **six bits, packed** (unusual): the difference in 6 bits, four numbers in
   three bytes, unpacked with `vpmultishiftqb` (AVX-512 VBMI). As wide a bound as
   today's with 288 instead of 384 bytes a row, one pass. Weakness: only on VBMI
   processors; gains less than 2.
Not built: bounds from the 3-bit codes (main's ivf_sure: 3,000 rows of a cluster
stay within their width at 1M); leaving rows out by their distance to the centroid
(not certain).

Simulation (`tools/sim_list_codes.c`, the bench's 1M rows, 60 queries, lists by
k-means of the query's cluster; exact distances a query: rows whose bound reaches
the final k-th / in the walk as it is / with a list's best 10 by estimate first):

| codes | width of the bound | ideal | walk as now | best 10 first |
|---|---|---|---|---|
| 8 bits as now | 0.00726 | 82 | 219 | 129 |
| 8 bits, centred | 0.00399 | 26 | 106 | 45 |
| difference to the centroid, 8 bits | 0.00292 | 24 | 103 | 43 |
| …, centred | 0.00161 | 15 | 77 | 27 |
| …, 6 bits, centred | 0.00660 | 41 | 143 | 70 |
| …, 4 bits, centred | 0.02923 | 980 | 1316 | 1170 |

(4,379 rows a cluster in the simulation, 3,320 in the engine.)

## Results (date, machine: nproc and CPU model, data size)
None yet.

## Tests
None yet.

## Changes
None yet (this file and `tools/sim_list_codes.c`).

## Risks and open points
- An exact search must stay exact: every rounding in `α`, `t` and the square roots
  needs its slack, as the bounds of vcache_scan.c have.

## Log (newest first)
2027-01-01 20:00 UTC: all earlier proposals are decided, none returned. Measured
main (2 cores, Xeon 2.30 GHz, AVX-512 + AMX): per search at 1M rows r95 82-93 us,
r99 106-123, exact 165-190 (`MINIDB_VTIME=1 tools/vq.py`); the statement itself
15 us; memory alone reads a list's 384 bytes a row in 20 ns, a scattered vector in
150 ns (the walk: 34 ns and 330 ns). Chose the exact walk: its bound is twice to
five times wider than it has to be. Simulation above. Next: method `centred` in
ivf_lists.c (t per row when the copies are made) and ivf_search.c (α per list,
the bound), counts of exact distances and `tools/vq.py` against main.
