# Experiments

| Area | Method | Status | Key numbers | Branch or commit |
|---|---|---|---|---|
| distance | scalar_f64 (vector.c, no area switch yet) | default | not measured yet | main |
| vector_index | none (exact: full sort of all rows) | default | not measured yet | main |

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
