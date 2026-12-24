# Proposal: vector_scan prepared
Status: in progress
Checked at: - (on main 7090118)
Switch: MINIDB_CLUSTERS_PREPARED=0 (off: as main); asks to become the default: yes (on this branch it is)

## Idea
Since vector_scan clusters a bulk load of vectors makes the lists of an ivf index, and
CREATE VECTOR INDEX takes them over. What is left of the build is measuring: the numbers
of the search estimate (`ivf_est_ready`: 40-50 ms at 200,000 rows, on both cores) and
ivf_rank's slacks for the targets 0.95 and 0.99 (`ivf_rank_calibrate`: 11-14 ms; 28-50
ms at 1M), 85-95% of `vec_index_build` and `vec1m_build` (callgrind and MINIDB_VTIME).
Both keep what they measured and use it again while the table has not changed by a
quarter. So the load can measure them too, right after it has made the lists
(`vclusters_grow` -> `vindex_measure`, which calls what CREATE VECTOR INDEX of the
default method calls): the index then only takes over what is there.

This moves work from CREATE VECTOR INDEX into the load, as vector_scan clusters did with
the lists; it does not make it less. A load of vectors that never gets an index pays for
it (50-80 ms at 200,000 rows, 100-190 ms at 1M, of loads of 2 and 13 s here).

## Results (2026-12-24, 2 cores, Intel Xeon 2.80 GHz Cascade Lake, no AMX; full size)
First numbers (`tools/ab.py -n 7`, main 7090118 against this branch, medians in s):
vec_index_build 0.085 -> 0.001; vec_exact, vec_index_query, vec_filter1 and
vec_index_insert the same; one run of the 1M group: vec1m_build 0.172 -> 0.001, every
recall the same.

## Tests
So far: full run 6388/6388, quick checking run 1820/1820;
`tools/clusters_prepared_same.py` (new: one script with the switch on and off, outputs
compared byte for byte: searches at 0.95, 0.99 and 1 with filters, their EXPLAIN QUERY
PLAN, more rows, deletes, a second index, DROP and CREATE again): 0 differ for the
default, 60,000 rows, USING ivf_est / ivf / ivf_probe / flat, MINIDB_VECTOR_INDEX=ivf_est
/ ivf / flat, and on the checking build; `tools/probe_recall.py --rounds 6` for ivf_rank
and ivf_est prints the same with and without.

## Changes
`src/vclusters.c` (the call and the switch), `src/vindex.c` (`vindex_measure`),
`src/exec_int.h` (its declaration), `tools/clusters_prepared_same.py` (new).

## Risks and open points
(to come)

## Log (newest first)
2026-12-24 16:35 CET: found in a profile of CREATE VECTOR INDEX, built, first numbers.
Next: gate with the switch on and off, clang, the 1M group and the load's time measured
in turn.
