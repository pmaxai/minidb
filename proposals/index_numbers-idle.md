# Proposal: index_numbers idle
Status: in progress
Checked at: -
Switch: MINIDB_INDEX_NUMBERS=idle (new) | create (what main does); asks to become the default: yes

## Idea
The first item of "Ideas" in EXPERIMENTS.md, from the decision on
exp/vector_scan-prepared: a bulk load of vectors makes the lists of an ivf index
(vector_scan clusters) and CREATE VECTOR INDEX takes them over; what is left of the
statement is measuring (the estimate's numbers, `ivf_est_ready`; ivf_rank's slacks for
0.95 and 0.99, `ivf_rank_calibrate`): 40-110 ms, 98% of `vec_index_build` and
`vec1m_build`. Measured at the load it only moved (dropped for that). Measured when no
input has come for 100 ms after the load (`db_idle` -> `vectors_idle`, where rows that
wait are placed already) nobody waits for it: the index, or the first search below
recall 1, finds the numbers made, exactly those it would have measured, as long as the
table has not changed by a quarter since.

Approaches considered:
1. **In idle time, on the lists of a load that no index has taken (this).** The same
   function calls as CREATE VECTOR INDEX (`vindex_measure`, as on
   exp/vector_scan-prepared), with a look at the input between the two measurements.
2. **Stopped inside a measurement when input comes** (a check in the loops over lists
   and sample queries, the half-made numbers thrown away): a statement that comes while
   the numbers are measured would wait under a millisecond instead of up to the 40-80 ms
   of the estimate's part. Not built yet: see Risks.
3. **Unusual: measured by a thread of its own while the main thread reads on.** The
   lists would be read by a search and written by the measuring at once. Not built.

## Results
First numbers (the machine busy with another job, 200,000 x 384, a pause of 0.4 s
after the load, as the benchmark has while it computes the true answers): CREATE VECTOR
INDEX 79.0 -> 2.6 ms; without a pause 46.6 ms either way; the same answers.

## Tests
None yet.

## Changes
`src/vclusters.c` (vectors_idle), `src/vindex.c` (vindex_measure), `src/exec.c`,
`src/exec_int.h`, `src/methods.c`.

## Risks and open points
- A statement that arrives while the numbers are measured waits for the measurement in
  progress (the estimate's part: 40-50 ms at 200,000 rows, more at a million). Today the
  first search below recall 1 or the CREATE waits that long always.

## Log (newest first)
2026-12-25 00:25 UTC: branch from main 1d149ea; first version: vectors_idle measures
for lists without an index. Next: numbers on a quiet machine at 200,000 and 1M rows,
a tool that compares idle and create with pauses, the gates; then approach 2.
