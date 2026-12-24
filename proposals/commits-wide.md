# Proposal: commits wide
Status: in progress
Checked at: - (on main 95540c8)
Switch: MINIDB_COMMITS=wide (new) | grouped | single; asks to become the default: yes (on this branch it is)

## Idea
Method grouped lets short changes that wait in the input share a commit: statements of
up to 1 ms and 16 KB of text, in groups of up to 2 ms. Two benchmarks send a few
statements that each take a little longer, one after the other, and pay a sync each:
`vec_index_insert` (10 INSERTs of 1,000 vectors: 18 syncs, 22-28 ms of 56-63) and
`embed_docs_potion` (20 INSERTs of 100 texts, 57 KB each: 20 syncs, 17-24 ms of 60-78;
traced with a shim around fdatasync). Method wide: a group that holds back fewer than 32
answers may last up to 100 ms, of statements of up to 20 ms and 1 MB of text each. Many
quick statements are grouped exactly as before (2 ms): their answers are many, and the
client reads them on the other core while the next statements run (one group of all
10,000 single inserts was slower: 0.053 -> 0.069 s).

## Results (2026-12-24, 2 cores, Intel Xeon 2.80 GHz Cascade Lake; full size)
`python3 tools/ab.py -n 9 --bench vec_index_insert,embed_docs_potion,single_inserts`,
main 95540c8 against this branch in turn, medians (best):

| Benchmark | main | wide |
|---|---|---|
| vec_index_insert | 0.060 (0.055) s | 0.045 (0.040) s |
| embed_docs_potion | 0.067 (0.056) s | 0.048 (0.040) s |
| single_inserts | 0.064 (0.053) s | 0.065 (0.051) s |

## Tests
(to come: gate with wide and grouped, clang)
So far: full run 6388/6388, quick checking run 1820/1820;
`tools/probe_commit_groups.py` (now with `--big`: statements of thousands of rows, kills
while such groups are open, three processes with them, and `--method`): 0 problems for
wide and grouped, also on the checking build; it fails when answers are printed before
their commit.

## Changes
`src/commits.c` (the limits by method), `src/methods.c` (the method), 
`tools/probe_commit_groups.py` (`--big`, `--method`).

## Risks and open points
- Answers of a group are held back for up to 100 ms (2 ms before), and as before for as
  long as the statement after them runs.

## Log (newest first)
2026-12-24 14:40 CET: built and measured (above). Next: where the rest of the two
benchmarks goes (profile), a group over the end of a read (the 20 texts' statements make 4
groups: the next one is not always in memory whole), then the gate.
