# Experiments

| Area | Method | Status | Key numbers | Branch or commit |
|---|---|---|---|---|
| distance | scalar_f64 (distance.c) | kept | quick vec_exact 0.085 s (5 queries, 20k×384) | main |
| distance | avx2_f64 (AVX2+FMA, f64 accumulators) | kept | quick vec_exact 0.062 s, vec_index_query 0.454 → 0.279 s | main |
| distance | avx512_f32b (avx2_f32b with 16 lanes, blocks of 64) | kept (no gain) | quick medians of 3 vs avx2_f32b: vec_exact 0.037 → 0.038 s, vec_index_query 0.193 → 0.202 s, vec_filter50 0.042 → 0.035 s (noise; per-row overhead and memory dominate) | main |
| distance | avx2_f32b (cosine and L2: f32 FMAs over blocks of 32, blocks summed in f64) | default (if CPU has AVX2) | quick, medians of 3 vs avx2_f64: vec_exact 0.045 → 0.036 s, vec_index_query 0.267 → 0.211 s, vec_filter50 0.083 → 0.031 s; L2: 120 queries over 20k×384 incl. load 803 → 516 ms; distances within 8e-9 relative | main |
| distance | cosine with the constant query's b·b computed once per statement (cos2: a·b, a·a per row) | dropped (no clear gain) | quick vec_index_query pairs 0.266/0.252/0.241 → 0.232/0.217/0.261 s; 10 queries over 20k×384 equal; results bit-identical | not committed (2026-12-18) |
| vector_index | flat (exact: full sort of all rows) | default | quick vec_index_query 0.28 s (30 queries) | main |
| sort | top-k heap for ORDER BY … LIMIT (ties by arrival) | default | vec_exact 0.060 → 0.032 s, vec_index_query 0.255 → 0.151 s | main |
| sort | stable merge sort of all rows | kept (no LIMIT, DISTINCT) | — | main |
| sort | top-k: ORDER BY keys computed first; a row that cannot enter the full heap is dropped before its result columns are computed or anything allocated (only when all result columns are plain columns) | dropped (no gain) | 200 exact searches over 20k×384 (2 cores Xeon @ 2.30GHz, 2026-12-19), 6 alternations: before 0.66–0.80 s, after 0.68–0.96 s; quick vec_index_query medians 0.091 → 0.097 s (noise); outputs identical. The scan is memory-bound (30 MB of f32 per query), per-row overhead is not the limit | not committed (2026-12-19) |
| embed | bert_f32 (AVX2 4×2-blocked matmul, big products split over 2 threads) | default | quick embed_docs_minilm 13.0 → 8.0 s (200 texts), embed_query 5 ms | main |
| embed | batch: the embed() texts of one INSERT/UPDATE prefetched, one text per thread (main + helper), no product split | default (2+ texts) | quick embed_docs_minilm medians of 3: 7.15 → 6.60 s; 100 texts: 3.47 → 2.77 s | main |
| embed | fast AVX2 GELU (A&S 7.1.26 erf + polynomial exp, max diff 1.2e-7 vs erff) | default | 100 texts, medians of 3: 3.24 → 2.80 s real, 6.30 → 5.39 s CPU | main |
| embed | bert_f32_erff (GELU with libm erff) | kept | see above | main |
| embed | AVX2 polynomial exp for the attention softmax | dropped (no gain) | 100 texts medians of 3: 3.01 → 2.96 s (noise) | not committed (2026-12-18) |
| embed | bert_f32_1thread (same, one thread) | kept | quick embed_docs_minilm 13.0 s; 18.4 s before blocking | main |
| embed | matmul loop interchange (outputs outer, tokens inner) | dropped | quick embed_docs_minilm 9.3 → 9.9 s | not committed (2026-12-18) |
| embed | AVX-512F 4×2 matmul kernel | dropped (no gain here) | quick embed_docs_minilm medians 9.53 → 9.45 s (noise) | not committed (2026-12-18) |
| embed | weights: F32 tensors used in place from the mmap'd model.safetensors; a batch (2+ texts of one INSERT) copies them out first (MINIDB_EMBED_COPY=1: always copy) | default | quick open_embed 0.085/0.070 → 0.029/0.033 s; embed_docs_minilm with weights left mapped was slower in the bench (5.5/6.0 → 7.1/6.8 s), with the copy before batches 5.5/5.8 vs 6.2/5.4 s (noise) | main |
| embed | static (model2vec mean of rows) | default for potion | embed_docs_potion 0.01 s | main |
| access path | rowid binary search for WHERE ipk = const (hit = the row; miss needs ordered rows) | default | quick pk_lookup 9.4 → 0.014 s (5000 q); 2.52 s with an O(n) order check per query | main |
| access path | column index: row positions sorted by index columns + rowid, lazily built, invalidated by Table.version | default (WHERE col = const) | quick index_lookup 16.6 → 0.040 s (5000 q) | main |
| join | index nested loop: per level rowid / column-index lookup from ON (+ WHERE if not LEFT), level 0 rowid ranges (access.c) | default | quick join3 timeout (>60 s) → 0.020 s (20 q); group_by now runs: 0.032 s | main |
| join | plain nested loops | kept (levels without a usable term) | join3 > 60 s | main |
| join | automatic index: a join level on a statement temp table (CTE / FROM subquery result) with `col = key` gets a plain index on col (access.c auto_index_add; only when no stored value would be converted by the comparison), lookups from 16 rows | default | quick hybrid 0.724 → 0.232 s (medians of 3 vs the postings commit; the outer LEFT JOINs of 20k rows against the 50-row kw/mv CTEs were 2M ON evaluations per query); join3, group_by unchanged; 2400 random temp-table joins identical before/after | main |
| access path | range terms on rowid / indexed column (BETWEEN, <, >, …) narrow one-table scans | default | quick range 0.59 → 0.45 s | main |
| sort | presorted scan: index/rowid order matches ORDER BY → stop after offset+limit rows | default | quick range 0.45 → 0.04 s | main |
| executor | constant calls cached per statement | default | vec_exact 5.19 → 0.076 s (vector('…') was parsed per row) | c98b407 |
| executor | constant text vector arguments ('[…]' without vector()) parsed once, cached on the argument | default | 20 exact queries over 20k×384: 19.6 → 0.12 s | main |
| codec | vectors encoded/decoded with one memcpy on little-endian hosts (was a byte loop per float; same file format) | default | open + SELECT 1 on 20k×384: medians 28 → 23 ms; dec_value was 42% of instructions of open + 5 searches | main |
| storage_commit | snapshot diff + COW apply (store.c) | default | 99 single-row commits on 100k rows: 0.25 s; file 3.7 MB | main |
| storage_commit | full tree rebuild per dirty table | dropped (kept as bulk path) | same case: 1.98 s; file 7.3 MB | 7d909a5 |
| branch_pages | keep all: while 2+ branches exist no committed page is freed; sweep at open and after DROP BRANCH | dropped (superseded the same day) | 2000 single-row UPDATEs on a branch of a 0.5 MB file: file 0.52 → 25.1 MB, 0.50 s | d06643d |
| branch_pages | page owner + birth per page allocated in the session; a branch frees eagerly the pages it wrote after its last fork (pager_set_owner), the rest leaks until the sweep | default | same case: 0.52 → 1.01 MB, 0.27 s (2 cores Xeon @ 2.10GHz, 2026-12-19) | main |
| build | -falign-loops=32 -falign-functions=32 on the fast build | dropped (no gain) | quick, 3 alternations, medians: vec_exact 0.037 → 0.038 s, vec_index_query 0.129 → 0.133 s | not committed (2026-12-19) |
| build | -O3 instead of -O2 on the fast build (-march=native kept) | dropped (no clear gain) | quick, 3 alternations, medians (2 cores Xeon @ 2.30GHz, 2026-12-19): vec_exact 0.026 → 0.031 s, vec_index_query 0.095 → 0.092 s, embed_docs_minilm 5.41 → 5.25 s, hybrid 0.203 → 0.183 s; all within the run-to-run noise (±20%) | not committed (2026-12-19) |
| text_index | scan: MATCH tokenizes each row's indexed columns per query and tests the query tree (fts_match.c; token scratch reused per row); bm25/rank add one more tokenizing pass per query (IDF) | kept (MINIDB_TEXT_INDEX=scan) | quick keyword bench (50 × ORDER BY rank LIMIT 10, 20k docs): 1.50 s → 1.08 s with the ASCII fast path in unicode61 (2026-12-19, 2.10 GHz); ~70% of the time is tokenizing | main |
| text_index | postings: term → ascending row positions (any column), built on first use per Table.version (fts_index.c); `t MATCH const` narrows the scan to the candidate rows (AND = intersect, OR = union, NOT = left, NEAR = all phrases), which MATCH still tests exactly; bm25 n_p = posting count for one-word phrases, else candidates tokenized | default | quick keyword 1.00 → 0.045 s, hybrid 0.90 → 0.72 s (2 runs each, 2 cores Xeon @ 2.10GHz, 2026-12-19); fts_matchdiff (--bm25, 3 tokenizer specs) identical to scan | main |

Status is one of: default, kept, dropped, in progress.

## Ideas
- Hybrid breakdown (2026-12-19 11:05, 2 cores Xeon @ 2.30GHz, file db,
  20k docs × 384 dims, 10 queries, open 0.025 s subtracted): embed (incl.
  model load) 0.040 s, vector top-50 scan 0.07 s (7 ms/query for 30 MB:
  ~4 GB/s, rows scattered in malloc blocks), keyword top-50 0.015 s,
  outer `hdocs LEFT JOIN kw LEFT JOIN mv WHERE kw.id IS NOT NULL OR
  mv.id IS NOT NULL` 0.023 s (115 ns per hdocs row, 2 auto-index
  lookups each); full query 0.158 s. At 200k docs the scan and the outer
  loop grow 10×: IVF / contiguous block first; then a planner rewrite of
  `WHERE l1.k IS NOT NULL OR l2.k IS NOT NULL` over LEFT JOIN lookups
  into driving from l1 ∪ l2 (lookups into the big table by key) would
  remove the outer scan. Measure with tools/hybrid_parts.py (--n 200000
  for the full size).
- Expr is 408 bytes, 184 of them the embedded FtsMatchCache (Expr.fts_store)
  that only EX_MATCH nodes use: allocate it in the statement arena at bind
  (bind has no arena today: give BindScope one, or let the parser allocate
  it for MATCH and `t = q` nodes) → Expr ~224 bytes, a smaller AST for
  every query. Speed step 2026-12-19 after two-MATCH AND: Expr 392 → 408
  bytes, quick hybrid medians of 6 before/after 0.212 → 0.224 s, then with
  the comb fields moved behind one pointer 0.203 → 0.214 s (noise ±10%).
- Keyword index (stage 8 step f): term → postings (row, column, positions)
  built lazily per Table.version, MATCH reading only posting lists; then
  compressed postings and block-max WAND for `ORDER BY rank LIMIT k`.
  Compare against the scan method (fts_match.c) on the keyword bench.
- Dedicated top-k vector scan (speed step 2026-12-19, callgrind of 30
  index queries over 20k×384): the distance loop is ~50% of instructions,
  the generic per-row path (eval_expr, call_function, arg_vector,
  collect_row, arena allocs, heap compares) ~40%. A scan that recognises
  `ORDER BY vec_distance_*(col, const) LIMIT k` and loops over the vectors
  directly (with the contiguous block) should remove most of the 40%.
  2026-12-19 (2.30 GHz machine): skipping losing rows before their
  result columns did not change wall time (see table): instructions are
  not the limit, bytes are (30 MB of f32 per query). So for the flat scan:
  a half-size (f16) or int8 copy scanned first + exact re-rank of the
  best ~4k candidates, or stored norms; for real gains IVF/HNSW.
- First-query warm-up (found 2026-12-19, speed step after branches): right
  after a 20k×384 INSERT on a file, exact queries take 7–9 ms for the
  first ~5, then 4.3–4.7 ms, in every build; not malloc thresholds
  (fixed MALLOC_*_THRESHOLD_ same), not time-based (0.5 s pause same),
  instructions per run equal (callgrind). quick vec_exact (5 queries)
  is mostly this warm-up and moves ±20% with code placement alone
  (branches commit: 0.029 → 0.035 s with 99,742,759 vs 99,744,102
  instructions). Suspects: TLB misses over 7500 row pages (try the
  contiguous vector block with madvise(MADV_HUGEPAGE)), CPU clock ramp.
- Column indexes kept up to date on INSERT (sorted insert / B-tree in memory)
  instead of a rebuild after every change; persist them in the file.
- embed (BERT): int8 weights with AVX-512 VNNI; more than one helper thread
  when nproc > 2 (texts of one INSERT); batch several short texts into one
  forward pass (bigger matmuls); f32 layernorm.
- Vectors stored in one contiguous, 64-byte aligned block per table column
  (struct-of-arrays), separate from row storage, memory-mapped from the file.
- Distance: let the compiler vectorize first (-fopt-info-vec), then AVX2/FMA
  intrinsics chosen at run time; float32 dot product on normalized vectors.
- Exact search: per-thread partial top-k heaps, merged at the end (2+ cores).
- Quantized scan (int8 or 1-bit sign codes + popcount) with exact re-ranking.
- IVF (k-means clusters) and HNSW graph as vector_index methods.
- Executor: tree-walking evaluator first; later bytecode VM or batch execution.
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

## distance: scalar_f64 vs avx2_f64
Idea: the scalar loop (three dependent f64 sums) is latency-bound and the
compiler can't vectorize it (no reassociation without -ffast-math). AVX2:
widen 8 floats to two registers of 4 doubles, 6 FMA chains. Products of
two floats are exact in a double, so only the summation order changes.
Results (2026-12-18, 2 cores Xeon @ 2.10GHz, quick bench 20k×384, median of
3 alternating runs): vec_exact 0.085 → 0.062 s, vec_filter50 0.096 →
0.074 s, vec_index_query 0.454 → 0.279 s. Profile before: vec_cosine_f64
61% of search instructions, merge sort + value_compare 15%.
Strengths and weaknesses: same precision as the reference; needs AVX2+FMA
(chosen at run time, scalar elsewhere). Still converts the query vector
and recomputes its norm for every row.
Decision and reason: avx2_f64 is the default when supported; scalar_f64
kept as the reference and fallback.
Next ideas: query norm once per query; stored norms per vector; f32
accumulation for ranking + f64 re-score of the top k; AVX-512 variant.

## embed: matmul loop order and AVX-512 (speed step, 2026-12-18)
Idea: (1) keep two weight rows in L1 and stream all tokens past them
instead of streaming the whole weight matrix from L3 per 4 tokens;
(2) the same 4×2 kernel with 16-float AVX-512 registers.
Results (2026-12-18, after ab32aee, 2 cores Intel Xeon @ 2.10GHz with
AVX-512 incl. VNNI/BF16/FP16, quick embed_docs_minilm, 200 texts):
(1) 9.3 → 9.9 s (slower); (2) medians of 3: 9.53 → 9.45 s (noise), numpy
reference min cosine 1.0000000. Pure embed() of a 100-word text: 52 ms
with 2 threads, 72 ms on one; callgrind: matmul 47% of instructions,
erff 11%, expf 6%, rest of bert_embed 11%.
Strengths and weaknesses: (2) halves matmul instructions but this CPU
seems to have one 512-bit FMA unit, so FMA throughput is unchanged.
Decision and reason: both dropped (rule: ≥5% faster). The one-thread
time (72 ms) is near the AVX2 FMA bound (~41 ms of FMAs per text), so
gains must come from fewer MACs or more cores: int8 weights with VNNI,
both cores on whole texts (rows of one INSERT), fast erf/exp.

## branch_pages: keep all vs owner + birth (2026-12-19)
Idea: branches share the catalog and row trees of their source (CREATE
BRANCH writes only the branch list), so a page freed by one branch's
copy-on-write commit may still be used by another. Keep all: free nothing
while 2+ branches exist; the sweep at open (every branch is loaded, so
every reachable page is marked) and after DROP BRANCH frees the rest.
Owner + birth: the pager records, for each page allocated in the session,
the branch that wrote it and a sequence number; a branch remembers the
sequence of its last fork (CREATE BRANCH from it, or its own creation).
A page the current branch wrote after that fork cannot be in any other
branch, so it is freed eagerly as with one branch.
Results: 2000 single-row UPDATEs on a branch, each its own commit, of a
2000-row file (0.5 MB): keep all 25.1 MB / 0.50 s, owner + birth 1.0 MB /
0.27 s. 100 branches of a 50 MB file: +0 bytes either way.
Strengths and weaknesses: owner + birth needs 12 bytes per page in memory
and nothing on disk; pages loaded from the file are never freed eagerly
by a branch while others exist (they wait for the next open's sweep).
Decision: owner + birth is the default; keep all is not kept as a method
(same format, strictly more space; it is owner + birth with no owners).

