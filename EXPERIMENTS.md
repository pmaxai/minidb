# Experiments

| Area | Method | Status | Key numbers | Branch or commit |
|---|---|---|---|---|
| distance | scalar_f64 (vector.c, no area switch yet) | default | not measured yet | main |
| vector_index | none (exact: full sort of all rows) | default | not measured yet | main |
| storage_commit | snapshot diff + COW apply (store.c) | default | 99 single-row commits on 100k rows: 0.25 s; file 3.7 MB | main |
| storage_commit | full tree rebuild per dirty table | dropped (kept as bulk path) | same case: 1.98 s; file 7.3 MB | 7d909a5 |

Status is one of: default, kept, dropped, in progress.

## Ideas
- Vectors stored in one contiguous, 64-byte aligned block per table column
  (struct-of-arrays), separate from row storage, memory-mapped from the file.
- Distance: let the compiler vectorize first (-fopt-info-vec), then AVX2/FMA
  intrinsics chosen at run time; float32 dot product on normalized vectors.
- Exact search: per-thread partial top-k heaps, merged at the end (2+ cores).
- Quantized scan (int8 or 1-bit sign codes + popcount) with exact re-ranking.
- IVF (k-means clusters) and HNSW graph as vector_index methods.
- Executor: tree-walking evaluator first; later bytecode VM or batch execution.
- ORDER BY … LIMIT k: bounded top-k heap instead of sorting every row.
- read_vectors(): stream straight into the target table's vector block
  instead of a temporary Table (copies every vector twice today).
- Joins: nested loops today (wide row per combination); hash join on
  equality ON/USING, or index nested loop once stage 5 indexes exist.
- CTEs/FROM subqueries are materialized; a pull-based (iterator) executor
  would let an outer LIMIT stop a recursive CTE and avoid copies.
- Correlated subqueries re-bind and re-allocate per outer row; bind once
  and keep per-run state separate (or decorrelate IN/EXISTS into a hash
  semi-join).

## storage_commit: full rebuild vs snapshot diff
Idea: (a) rebuild a dirty table's whole B+tree at every commit; (b) keep,
per committed tree, its Row pointers (refs held) and diff the table against
them at commit, applying only inserts/replaces/deletes copy-on-write.
Results (2026-12-18, 2 cores Xeon 2.30GHz, 100k rows, open + 50 single
INSERTs + 49 single UPDATEs, median of 3): (a) 1.98 s, file 7.3 MB;
(b) 0.25 s, file 3.7 MB.
Strengths and weaknesses: (b) needs no change tracking in the write paths
(ALTER, REPLACE, UPDATE of the rowid all just work), costs one O(n)
pointer walk per dirty table per commit and 8 bytes per row; (a) is
sequential and still used when more than n/4+16 rows changed.
Decision and reason: (b) is the default; (a) stays as the bulk path.
Untested idea: explicit per-statement change lists (O(changes), no O(n)
walk) if the walk ever shows up in profiles of huge tables.
