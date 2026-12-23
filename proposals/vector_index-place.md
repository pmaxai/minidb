# Proposal: vector_index place
Status: ready
Checked at: 6280b3f (merged with main at 45cacd9)
Switch: MINIDB_IVF_PLACE=fast gives the placement as it was (default: checked); asks to become the default: yes (it is one on this branch)

## Idea
Without AMX tiles a row is placed into the nearest list of its 3 nearest
coarse groups (ivf.c nearest_fast; with tiles every centroid is tried).
The coarse groups are k-means groups of the centroids, about √nlist of
them; on clustered data one group holds the lists of several clusters
that have nothing to do with each other, its centre is the mean of them
all, and the group of a row's own cluster is now and then only the 4th
or 5th nearest. Such a row lands in a list of another cluster, far from
its centroid.

Measured on the bench's 1M x 384 rows on a processor without tiles (2000
lists, 44 coarse groups): 237 rows (0.024%) are not in their nearest
list, at 1.28-1.35 from their centroids where rows lie at 0.45; for each
of them the nearest centroid's group was 4th or 5th. They are few, but a
list's radius is its farthest member: 61 lists get a radius above 1.0
(the others: 0.39-0.48), and a list with such a radius can never be left
out by its bound. What that costs:
- an exact search reads 68 lists instead of 6 (the annulus cut leaves
  only a few rows of the 62, so the rows tested are 3551 against 3323);
- queries far from the data (the bench's hybrid: embeddings of real
  text against random clusters) cannot prove anything with such radii
  and go to the scan of all rows: hybrid 0.2 s against 0.037 s;
- on smaller or lower-dimensional data it is much worse (tools/probe_place.py,
  150,000 x 96 in 300 clusters: 283 of 513 lists and 2766 rows per exact
  search, against 3.5 lists and 705 rows);
- the groups of exp/vector_index-tree get radii with which nothing is
  left out: there 4 of 50 exact searches went to the scan (vec1m_exact
  0.06 s against 0.015 s). That is how this was found.
On a processor with AMX tiles none of this happens, which is why the
numbers in EXPERIMENTS.md (measured with tiles) do not show it.

The change: the build's last k-means round notes what rows have on
average as squared distance to the centroid found (Ivf.typ2; after
loading from a file: from the stored distances, else from the lists). A
row that the groups place more than 3 times that far (FAR) is tried
against every centroid (ivf_nearest). That is rare (237 of 1M rows: 0.5
products more per row, on 179), and where it is not rare and seldom
finds another list (data with many rows far from every centroid: fewer
than 1 in 8 of the first 64 or more checks, and more than 1% of the rows
checked) the thread gives the check up.

Approaches thought of, and why this one:
- (A, this one) check only the rows that look misplaced. Cheap, and
  exact for what matters (the radius).
- (B) more groups probed for every row (PROBE 3 -> 5): +50% products for
  every row, and still no guarantee.
- (C) exact placement by a bound: a group whose centre is farther than
  the best distance found + the group's radius cannot hold a nearer
  centroid. Rigorous, but the coarse groups of clustered data are as
  wide as they are apart (centroids of unrelated clusters around their
  mean): the bound excludes nothing. It would work with groups as fine
  as the data's clusters (exp/vector_index-tree makes such groups, after
  the lists are filled).

## Results (2026-12-23, 2 cores, Intel(R) Xeon(R) Processor @ 2.80GHz (model 85: AVX-512 VNNI, no AMX), full bench sizes)
Counts (the same in every run): 1M x 384 bench rows, 50 exact searches
(EXPLAIN QUERY PLAN): 67.9 -> 6.2 lists, 3551 -> 3323 rows read each;
radius of the lists: max 1.352 -> 0.621, above 0.6: 63 -> 1 list.
tools/probe_place.py (40,000 x 64, 120 clusters): 42.9 -> 2.1 of 256
lists, 497 -> 335 rows; --metric l2 --seed 2: 25.9 -> 3.2 of 400 lists;
--rows 150000 --clusters 300 --dims 96: 283.4 -> 3.5 of 513 lists, 2766
-> 705 rows. Answers as the exact scan's in all.

tests/bench.py through tools/method_ab.py (fast and checked in turn;
medians, best in brackets; seconds). This machine's times differ by
20-40% between processes for the same code, so only the first three
lines are beyond the noise:
| Benchmark | fast (as main) | checked | |
|---|---|---|---|
| hybrid (6 + 4 runs each) | 0.2068 (0.1477), 0.1953 (0.1636) | 0.0368 (0.0325), 0.0358 (0.0243) | x5.6, x5.5 |
| vec_filter1 | 0.0138 (0.0131), 0.0140 (0.0132) | 0.0116 (0.0108), 0.0093 (0.0065) | x1.19, x1.51 |
| vec1m_scan | 0.0307 (0.0200), 0.0228 (0.0213) | 0.0208 (0.0202), 0.0163 (0.0155) | x1.47, x1.40 |
| vec_exact (4 runs) | 0.0110 (0.0045) | 0.0089 (0.0079) | x1.24 |
| vec1m_exact | 0.0215 (0.0207), 0.0198 (0.0140) | 0.0199 (0.0184), 0.0167 (0.0134) | x1.08, x1.19 |
| vec1m_exact_f10 | 0.0198 (0.0167), 0.0201 (0.0188) | 0.0190 (0.0125), 0.0160 (0.0123) | x1.04, x1.26 |
| vec1m_exact_f1 | 0.0160 (0.0133), 0.0164 (0.0163) | 0.0158 (0.0143), 0.0163 (0.0107) | x1.02, x1.01 |
| vec1m_exact_f01 | 0.0097 (0.0081), 0.0097 (0.0058) | 0.0104 (0.0063), 0.0065 (0.0054) | x0.93, x1.48 |
| vec_index_build | 0.1351 (0.1194), 0.1313 (0.1210) | 0.1130 (0.1038), 0.1150 (0.0940) | x1.20, x1.14 |
| vec1m_build (4 runs) | 0.2613 (0.2262) | 0.2356 (0.2149) | x1.11 |
| vec_index_insert (4 runs) | 0.0894 (0.0779) | 0.0937 (0.0578) | x0.95 |
| vec_index_query, vec_filter50, vec1m_r95*, vec1m_r99* (4 runs) | | | x0.81-1.49, medians x0.98-1.09: noise |
Commands to repeat them:
`python3 tools/method_ab.py ivf_place fast checked -n 6 --only "hybrid,vec_exact,vec1m_scan,vec1m_exact,vec_filter1"`
(on a processor with tiles: with MINIDB_IVF_NO_AMX=1 in the environment,
which makes ivf.c place rows as a processor without them does), and
`python3 tools/probe_place.py` (sets MINIDB_IVF_NO_AMX=1 itself).

## Tests
At 6280b3f: tools/gate.sh ok with the default (checked) and with
MINIDB_IVF_PLACE=fast (full run 6388/6388, checking quick run 1820/1820,
main's new gate_probes.sh included, both). `CC=clang ./build.sh` ok
(clang 18; its checking build cannot be linked in this container: no
sanitizer runtime for clang is installed). No gcc-12 here (gcc 13.3).
Before the last two merges of main, at the first commit of the branch:
tools/probe_vec_index.py --method ivf / ivf_rank / ivf_est / ivf_probe: 0
differ each; tools/probe_vec_topk.py: 600 queries, 0 differ;
tools/probe_place.py: answers as the exact scan's (cosine and l2).

Seen on the way, on main as well (not from this branch; for the main agent):
- tools/gate_probes.sh with seed 49064 fails in `./minidb probe_cold_write.py
  --rounds 12` (its seed 49074, batch 27: `UPDATE a SET t = t || 'x', r =
  457.875 WHERE id > 4728 AND n < 46 RETURNING rowid, *` gives its rows in
  another order from a table read whole than from one still in the file).
  The same with MINIDB_IVF_PLACE=fast and without: one gate run of this
  branch failed there, the next (another seed) passed.
- `./build.sh unit` on this processor: FAIL test_mat8
  (unittests/test_mat8.c:99: ez < 4e-3: avx vnni 1 x 94 x 15 x 24:
  0.00491293), on main at 3259530 too.
- `tools/probe_recall.py --rounds 30 --method ivf_rank`: 6 of 360 groups
  below their target (seeds 20, 23, 30: e.g. "seed 23 changed: clusters
  384 dims n 17869 l2, between queries, k 10: recall 0.903 < 0.95", "seed
  20 grown: duplicates 64 dims, other queries: 0.700 < 0.8", "seed 30 a
  few more: clusters 64 dims, between queries: 0.980 < 0.99"), on main at
  3259530 too, with either placement, and with every centroid tried for
  every row (a scratch build): not the placement. --method ivf_est: 0
  below. EXPERIMENTS.md's "0 below" for ivf_rank is from 120 groups, that
  is seeds 1 to 10, so these three may fail on any processor: the
  scale of ivf_rank.c, measured on 40 rows as queries, does not always
  carry over to queries between or unlike the rows.
- tests/bench.py --seed 1 … 12 (other data and queries), the indexed
  vector benchmarks: all ok, for main at 51de16b and for
  exp/vector_index-tree (which has this placement); the least recall
  seen: vec1m_r99 0.992 (target 0.99: two more missed rows of 500 would
  fail it), vec1m_r95 0.964, vec_index_query 0.958 (main) / 0.961.

## Changes
- src/ivf.c: nearest_fast gives the score of the list it found;
  assign_run (the placement without tiles) tries the rows beyond
  AssignJob.far2 against every centroid; far_from (the threshold, the
  switch); ivf_build keeps the sample's mean squared distance of the last
  round in Ivf.typ2.
- src/ivf_int.h: Ivf.typ2. src/ivf_file.c: typ2 from the stored
  distances after loading.
- tools/probe_place.py (new).
Nothing in the file format, build.sh, tests/ or the core types.

## Risks and open points
- The lists of an index differ from those main makes without tiles (237
  rows of 1M elsewhere), so answers below recall 1 can differ in single
  rows; with tiles nothing changes.
- Data where many rows are far from every centroid (no clusters, heavy
  tails): the check costs up to 1% of the rows x nlist products before a
  thread gives it up (+11% of the placement at 2000 lists), per call of
  ivf_assign.
- Not measured with AMX tiles (none here): the code path with tiles is
  untouched (far2 is 0 when there are tiles).
- One row of the 1M (r 0.621, squared 0.386) stays where it is: below 3 x
  typ2 (0.49). FAR 2 would move it and check more rows of real data.

## Log (newest first)
2026-12-23 21:05 UTC: "Seen on the way" corrected (the recall probe's
three seeds are not this processor's alone) and the 12 seeds of the
bench added. Nothing else changed since 6280b3f.
2026-12-23 18:55 UTC: main merged twice more (to 45cacd9), the gate both
ways and clang at 6280b3f: ok. Ready.
2026-12-23 16:55 UTC: built and measured (above); gate on and off ok
before merging main's three commits of today 16:00-16:50 UTC.
