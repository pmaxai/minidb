# Proposal: list_codes centred
Status: ready
Checked at: 8213a43 (on main f5aecbb, the latest: nothing to merge; the commit after it changes only this file)
Switch: MINIDB_LIST_CODES=centred (new) | int8 (what main does); asks to become the default: yes (on this branch int8 still is: it stands first in `methods.c`; swap the two lines)

## Idea
An exact search over a list walk (`PRAGMA vector_recall = 1` with an index, and every
search without an index over a bulk load's clusters) reads the int8 copy of every row of
the query's data cluster: 3,320 bounds and 156 exact distances a search at 1M rows. Nothing
tried so far splits the cluster (EXPERIMENTS "exact search: …", 2026-12-22), so what can
shrink is the bound and the exact distances it leaves.

The bound of a row is `a ± |q||e|`, where `e` is what its codes miss (Cauchy-Schwarz: as
if `e` pointed at the query). With `u` the direction of the row's list's centroid, `e =
t·u + e'` and `q = α·u + q'`, so

    q·e = α·t + q'·e',    |q'·e'| ≤ sqrt(|q|² − α²) · sqrt(|e|² − t²)

which is as certain, and narrower the more of the query lies along the centroid: a query
that is near a list has most of its length there (cosine 0.79 on the bench's data), and
`e`, being rounding, hardly any. `t` is known when the list's copy is made (4 bytes a row,
in the gap that `CopyRow` had), `α` costs one product per list and query.

`t` needs no second look at the rows: `x·c = (1 + |c|² − r²) / 2` with `r` the member's
distance to the centroid, which the list keeps, and the codes' own product with `c`. The
load and the build cost what they did.

With a filter the rows that their bounds leave wait for the end of their list and then get
their exact distances nearest estimate first (the k-th distance settles after the first
k). Without one that loses: the pass over the copies is what the walk waits for, and exact
distances in between cost it little (1M rows, pairs in one process each: with waiting 124
us against int8's 140, in the list's order 115 against 134).

Approaches considered (area `list_codes`: how a list keeps its members' codes for bounds
that are certain):
1. **centred** (this): main's codes, the bound as above.
2. **planes**: the difference to the centroid in 8 bits as two planes of 4, the first
   alone read for every row. Simulated (`tools/sim_list_codes.c`): the first plane leaves
   27% of the rows. Measured outside the engine (lists scattered in memory): 192 bytes a
   row with its arithmetic 19.8 ns, plus the second plane for 27% 25.9 ns; main's 384
   bytes 26.7 ns. No gain: not built.
3. **six bits, packed** (unusual): as wide a bound as main's with 288 bytes a row. By the
   same measurements the pass would gain 5 ns a row and give back the exact distances
   that `centred` saves. Not built.
A row's time is its bytes from memory (14 ns for 192 bytes, 23.5 ns for 384, the
arithmetic 5 ns on top, hardly overlapping): fewer bits per dimension do not pay until a
first plane leaves under a tenth of the rows, and no rigorous bound of 4 bits does.

## Results (2027-01-01, 2 cores, Intel Xeon 2.30 GHz with AVX-512 and AMX; bench data, 384 dimensions)
Both ways in one process (`MINIDB_LIST_CODES=ab`: the copies as centred makes them, every
other search bounds as int8; thread CPU time per search, `tools/list_codes_ab.py -n 3
--queries 400`; ratio = median of the processes' ratios). The machine got slower during
the run (its memory reads 18 GB/s at the start, 10 GB/s at the end), so every row was
measured twice or three times; only the ratios compare. The last number of a cell is of
8213a43, the ones before it of earlier commits of this branch (the same bound but for its
allowances; exact distances the same).

| Exact search | int8 (main) | centred | | exact distances a search |
|---|---|---|---|---|
| 1M rows | 151 / 210 / 277 us | 127 / 189 / 245 us | x1.20 / x1.11 / x1.13 | 156 -> 77 |
| 1M, cat < 50 | 123 / 177 / 269 | 106 / 165 / 254 | x1.16 / x1.09 / x1.07 | 125 -> 36 |
| 1M, cat < 10 | 57 / 79 / 134 | 47 / 69 / 123 | x1.22 / x1.14 / x1.09 | 72 -> 30 |
| 1M, cat = 7 (1%: 30 rows get a bound) | 26 / 39 / 72 | 26 / 39 / 73 | x1.02 / x1.00 / x0.99 | 25 -> 19 |
| 200,000 rows | 48 / 66 / 94 | 39 / 54 / 77 | x1.23 / x1.23 / x1.17 | 85 -> 51 |
| 200,000, cat < 50 | 56 / 71 | 46 / 59 | x1.22 / x1.20 | 68 -> 24 |
| 200,000, cat < 10 | 20 / 35 / 38 | 16 / 32 / 35 | x1.19 / x1.11 / x1.09 | 34 -> 19 |
| 1M, 100 nearest rows (`--k 100`) | 314 | 243 | x1.29 | 714 -> 444 |

`tests/bench.py` with the methods in turn (`tools/method_ab.py list_codes int8 centred -n
5 --only …`, medians, on the machine as it was at the start): vec1m_scan 0.0066 -> 0.0060 s
(x1.10), vec1m_exact 0.0058 -> 0.0051 (x1.14), vec1m_exact_f10 0.0034 -> 0.0030 (x1.13),
vec1m_exact_f1, vec_exact (0.0010), vec_index_build the same. Again at the end, -n 6:
vec1m_exact 0.0121 -> 0.0108 (x1.12), vec_exact 0.0024 -> 0.0022 (x1.11), the others
within the noise of that hour (+-10% for the same method).

Loading 1M rows with its clusters (9 processes each in turn): 4.63 s of processor time as
int8, 4.65 s as centred; peak memory 3229 and 3228 MB. (A first version read every row's
vector again when the copies were made: 4.23 -> 4.97 s.)

Searches below recall 1 do not read these copies, nor does a filter that is scanned first
(`sub = 7`): nothing changes for them.

Commands to repeat them: `python3 tools/list_codes_ab.py -n 3 --queries 400 --parts
:,:_f50,:_f10,:_f1` (`--rows 200000`, `--k 100`), `python3 tools/method_ab.py list_codes
int8 centred -n 6 --only vec_exact,vec1m_scan,vec1m_exact,vec1m_exact_f10`.

## Tests
- `unittests/test_centred.c`: the inequality itself against products in doubles, for rows
  near and far from centroids of several lengths and queries near the centroid, along it,
  along `e` (where the bound without the split is exact) and anywhere; 8 to 400
  dimensions, 3,000 rows with 12 queries each: it holds everywhere, at most 1.00 of its
  width used.
- `tools/probe_list_codes.py` (new, in `tools/gate_probes.sh` for both builds): exact
  searches over tables of 17,000+ clustered rows, with and without an index, filters, k 1
  to 60, cosine and l2, against the executor's sort of every distance: 0 of 2,000 differ
  (seeds 1-6, 9, 11, 21, and the gate's).
- `tools/list_codes_ab.py`: every pair of a search bound both ways gave the same rows
  (400 queries each of the parts above, and l2, k 1, k 100).
- The steps of `tools/gate.sh` (a copy that goes on when `gate_probes.sh` reports a
  probe) with int8 at 2afd3bf and with `MINIDB_LIST_CODES=centred` at 8213a43: all ok,
  except probes that fail on main f5aecbb's own build with the same seeds (below). Between
  the two commits only the allowances of the centred bound and the unit test changed.
  Full run 6388/6388 and checking quick run 1820/1820 both ways; `tools/test_all_methods.sh`
  (it takes the two methods from `minidb_methods`): every method ok.
- `CC=clang ./build.sh` and both builds with gcc 13: ok; no gcc-12 here
  (`tools/warnings.sh`, `tools/macos.sh` on the changed sources, `tools/arm64.sh`: ok).
- Probe seeds that fail on main's own build (nothing of vectors in them):
  `probe_compound.py --ties --n 4000 --seed 837774` and `--seed 841551` (1 differ),
  `probe_norowid.py --rounds 150 --seed 837774` (also `--rounds 30 --rows 60` and `--file`
  on the checking build: 1 differ each), `probe_end_rows.py --rounds 60 --seed 835836`
  (1 differ), `probe_nested.py --rounds 20 --seed 835244` (1 differ).

## Changes
- `src/ivf_lists.c`: the area's switch (`ivf_centred_mode`), `ivf_centre_row` (a member's
  `t` and the length of the rest), `ivf_centre_query` (`α`, the length of the query's rest,
  the slack), `ivf_list_copy` fills them (cosine; an l2 list is left as int8 has it: `x·c`
  does not follow from `r` as closely when vectors are long).
- `src/ivf_int.h`: `CopyRow.t` (in the gap before `norm2`: 24 bytes as before),
  `IvfList.clen`.
- `src/vcache_scan.c`, `vcache.h`: `vcache_bound_centred`.
- `src/ivf_search.c`: the walk asks per list (of 6 rows or more: a product a list) and
  bounds by it; with a filter, `Waiting` and `nearest_first`; exact distances of an exact
  walk are counted for `MINIDB_VTIME`.
- `src/vindex.c`: `MINIDB_LIST_CODES=ab`. `src/methods.c`: the area.
- `tools/list_codes_ab.py`, `tools/probe_list_codes.py`, `tools/sim_list_codes.c`,
  `tools/gate_probes.sh` (two lines), `unittests/test_centred.c`.
- Nothing in the file format, `build.sh`, the core types, `tests/`, `docs/`.

## Risks and open points
- An exact search must stay exact. What is rounded: `α` and `|q|²` (float products:
  allowed 3e-5 of `|q|`, the worst case of a sum of 4096 floats), `t` (from `r`: allowed
  `r·(1e-6·r + 1e-4) + 2e-5`, the tolerance `ivf_reach` and `ivf_least` give `r`; measured
  2.8e-8 at most over 1M rows), the length of `e`'s rest (from the copy's `err`, rounded
  up, less the least `t` can be). The allowances cost 1% of the bound's width. If `r` ever
  became a rounded-up or approximate distance beyond that tolerance, `ivf_centre_slack`
  has to follow.
- l2 lists stay as they are: for long vectors `x·c` would have to be read from the rows.
- Without a filter the exact distances are still computed in the list's order (77 a
  search, 38 with waiting, which is slower there). Prefetching a waiting row's vector and
  computing it some rows of the next list later would keep the pass busy and the 38: not
  tried, about 8% of a search by the numbers above.
- Found on the way, for main (`src/reader.c`, not touched): of a search statement over a
  table of one row (15 us), the vector's text is read in 5.7 us (exp/vector_parse-blocks
  proposes 2) and passed over by `text_position` (0.6 us: UTF-8 bytes counted 8 at a
  time), the reader's `scan` (0.4), the copy for the thread that runs it (0.4), the
  lexer's `quoted` (0.5) and `embed_ahead_scan`'s `mentions` (0.2).

## Log (newest first)
2027-01-01 22:50 UTC: ready at 8213a43. Final measurements (third column of the table),
gate with centred; the probe seeds that fail on main listed above.
2027-01-01 21:00 UTC: `t` from the member's distance to the centroid instead of the row
(the load as before); unit test, probe in the gate, allowances for long vectors. Planes
and six bits measured outside the engine and left (see "Approaches").
2027-01-01 20:10 UTC: first version (rows read when the copies are made): 1M exact 146 ->
122 us, exact distances 156 -> 76; waiting for the end of the list pays only with a
filter; a list of few rows is bound as int8 (a filter that keeps 1% at 200,000 rows reads
900 lists of 3 rows each: 0.81 -> 0.97 of int8's time).
2027-01-01 19:20 UTC: all earlier proposals are decided, none returned. Measured main:
per search at 1M rows r95 82-93 us, r99 106-123, exact 165-190 (`MINIDB_VTIME=1
tools/vq.py`); the statement itself 15 us; memory alone reads a list's 384 bytes a row in
20 ns, a scattered vector in 150 ns (the walk: 34 ns and 330 ns). Chose the exact walk.
