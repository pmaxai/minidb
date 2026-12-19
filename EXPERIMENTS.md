# Experiments

| Area | Method | Status | Key numbers | Branch or commit |
|---|---|---|---|---|
| distance | scalar_f64 (distance.c) | kept | quick vec_exact 0.085 s (5 queries, 20k×384) | main |
| distance | avx2_f64 (AVX2+FMA, f64 accumulators) | kept | quick vec_exact 0.062 s, vec_index_query 0.454 → 0.279 s | main |
| distance | avx512_f32b (avx2_f32b with 16 lanes, blocks of 64) | kept (no gain) | quick medians of 3 vs avx2_f32b: vec_exact 0.037 → 0.038 s, vec_index_query 0.193 → 0.202 s, vec_filter50 0.042 → 0.035 s (noise; per-row overhead and memory dominate) | main |
| distance | avx2_f32b (cosine and L2: f32 FMAs over blocks of 32, blocks summed in f64) | default (if CPU has AVX2) | quick, medians of 3 vs avx2_f64: vec_exact 0.045 → 0.036 s, vec_index_query 0.267 → 0.211 s, vec_filter50 0.083 → 0.031 s; L2: 120 queries over 20k×384 incl. load 803 → 516 ms; distances within 8e-9 relative | main |
| distance | cosine with the constant query's b·b computed once per statement (cos2: a·b, a·a per row) | dropped (no clear gain) | quick vec_index_query pairs 0.266/0.252/0.241 → 0.232/0.217/0.261 s; 10 queries over 20k×384 equal; results bit-identical | not committed (2026-12-18) |
| vector_index | ivf: ~2√n k-means lists (rows placed via coarse groups), members sorted by distance to the centroid; exact search in lower-bound order with list and annulus (triangle-inequality) pruning; WHERE per candidate, filter-first scan under 20% selectivity, early fallback for far queries | default (2026-12-19) | full, same run vs flat: build 0.002 → 0.64 s, vec_index_query 2.89 → 0.126 s, filter50 0.98 → 0.051 s, filter1 0.38 → 0.28 s (scan), insert 0.14 → 0.11 s, hybrid 1.57 → 1.51 s (its real-text queries are far from the bench's clusters: scan); recall 1.000 | exp/vector_index-ivf |
| vector_index | flat (exact scan, no index data) | kept (default before 2026-12-19) | quick vec_index_query 0.28 s (30 queries) | main |
| sort | top-k heap for ORDER BY … LIMIT (ties by arrival); stable merge sort of all rows kept for no LIMIT / DISTINCT | default | vec_exact 0.060 → 0.032 s, vec_index_query 0.255 → 0.151 s | main |
| sort | top-k: ORDER BY keys computed first; a row that cannot enter the full heap is dropped before its result columns are computed or anything allocated (only when all result columns are plain columns) | dropped (no gain) | 200 exact searches over 20k×384 (2 cores Xeon @ 2.30GHz, 2026-12-19), 6 alternations: before 0.66–0.80 s, after 0.68–0.96 s; quick vec_index_query medians 0.091 → 0.097 s (noise); outputs identical. The scan is memory-bound (30 MB of f32 per query), per-row overhead is not the limit | not committed (2026-12-19) |
| embed | bert_f32 (AVX2 4×2-blocked matmul, big products split over 2 threads) | default | quick embed_docs_minilm 13.0 → 8.0 s (200 texts), embed_query 5 ms | main |
| embed | batch: the embed() texts of one INSERT/UPDATE prefetched, one text per thread (main + helper), no product split | default (2+ texts) | quick embed_docs_minilm medians of 3: 7.15 → 6.60 s; 100 texts: 3.47 → 2.77 s | main |
| embed | fast AVX2 GELU (A&S 7.1.26 erf + polynomial exp, max diff 1.2e-7 vs erff) | default | 100 texts, medians of 3: 3.24 → 2.80 s real, 6.30 → 5.39 s CPU | main |
| embed | bert_f32_erff (GELU with libm erff) | kept | see above | main |
| embed | dropped variants: polynomial exp in the softmax; matmul loop interchange; AVX-512F 4×2 kernel; AVX-512F 4×4 kernel (16 zmm accumulators, one hadd tree per 4 outputs) | dropped (no gain) | 100 texts 3.01 → 2.96 s; quick embed_docs 9.3 → 9.9 s; 9.53 → 9.45 s (noise); 4×4: quick embed_docs medians of 3 alternated 5.97 → 7.42 s (slower: AVX2 kernel already ~63% of the 2-core AVX2 FMA peak; 512-bit FMAs gain nothing here) | not committed (2026-12-18, 2026-12-19) |
| embed | bert_f32_1thread (same, one thread) | kept | quick embed_docs_minilm 13.0 s; 18.4 s before blocking | main |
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
| branch_pages | page owner + birth per page allocated in the session; a branch frees eagerly the pages it wrote after its last fork (pager_set_owner), the rest leaks until the sweep (dropped first try: keep all pages while 2+ branches exist, sweep at open, d06643d) | default | 2000 single-row UPDATEs on a branch of a 0.5 MB file: keep-all 0.52 → 25.1 MB, 0.50 s; default 0.52 → 1.01 MB, 0.27 s (2 cores Xeon @ 2.10GHz, 2026-12-19) | main |
| storage_read | first statement `SELECT … FROM t WHERE rowid/ipk = n` on a file: one B-tree descent (store_point) instead of loading all tables | default (that shape only) | quick open_query 0.013 → 0.002 s; 300k-row file 37 → 2 ms (2026-12-19) | main |
| build | -falign-loops=32 -falign-functions=32; -O3 instead of -O2 (-march=native kept) | dropped (no gain) | quick medians of 3: vec_exact 0.037 → 0.038 s, vec_index_query 0.129 → 0.133 s; -O3: all within ±20% noise | not committed (2026-12-19) |
| text_index | scan: MATCH tokenizes each row's indexed columns per query and tests the query tree (fts_match.c; token scratch reused per row); bm25/rank add one more tokenizing pass per query (IDF) | kept (MINIDB_TEXT_INDEX=scan) | quick keyword bench (50 × ORDER BY rank LIMIT 10, 20k docs): 1.50 s → 1.08 s with the ASCII fast path in unicode61 (2026-12-19, 2.10 GHz); ~70% of the time is tokenizing | main |
| text_index | postings: term → ascending row positions (any column) + forward index (each row's tokens as term ids; rows pinned by refs; new rows appended at INSERT) (fts_index.c); `t MATCH const` narrows the scan to the candidate rows (AND = intersect, OR = union, NOT = left, NEAR = all phrases), which MATCH still tests exactly; bm25 n_p = posting count for one-word phrases, else candidates tokenized | default | quick keyword 1.00 → 0.045 s, hybrid 0.90 → 0.72 s (2 runs each, 2 cores Xeon @ 2.10GHz, 2026-12-19); fts_matchdiff (--bm25, 3 tokenizer specs) identical to scan | main |
| text_index | forward index: MATCH/bm25 test candidate rows from term ids instead of tokenizing them (twice) | default (with postings) | full keyword (200k docs, 200 q) 2.17 → 0.85 s (medians of 3, 2026-12-19, 2.30 GHz) | main |
| text_index | top-k: `MATCH const ORDER BY rank LIMIT k` scores candidates in one loop (fts_match_topk), executor sees only rows that can reach the first k | default | full keyword 0.85 → 0.31 s (SQLite in-process 1.12 s) | main |
| join | semi-join filter on level 0 for `WHERE a.x IS NOT NULL OR b.y IS NOT NULL` over `colk = col0` levels (hash sets of numeric keys, access.c) | default | full hybrid 4.19 → 2.75 s; outer join 200k × two 50-row CTEs 48 → 9.5 ms/query | main |
| vector_scan | top-k pushdown: `ORDER BY vec_distance_*(col, const) LIMIT k` distances in one loop, all cores (vecscan.c), executor re-ranks the k (+ties); + software prefetch (row headers 32 rows ahead, all vector lines 8 rows ahead) | default | full, 2 alternations: vec_exact 0.60 → 0.27 s, vec_index_query 6.5 → 2.6 s, filter50 2.1 → 1.2 s, hybrid 2.35 → 1.36 s. Prefetch (2026-12-19, 2.30 GHz): 100 exact queries over 200k×384 in memory, middles of 4: 2.9 → 2.3 s (prefetch distance 4: 2.6 s); quick middles of 3: vec_exact 0.025 → 0.018, vec_index_query 0.090 → 0.064, filter50 0.033 → 0.029 s; + row headers 16 ahead in the WHERE pass: 100 queries `WHERE cat < 50` over 200k×384, medians of 5: 2.52 → 2.11 s; + numeric fast path for `col op number` AND chains (stored numbers compared directly, other rows evaluated): `cat < 50` medians of 3 2.38 → 2.08 s, 400 queries `cat = 7` medians of 4 3.16 → 2.40 s (an earlier attempt without prefetch gained nothing: row misses dominated) | main |

Status is one of: default, kept, dropped, in progress.

## Ideas
- Planner order (2026-12-19 16:05, dropped attempt): automatic indexes
  carrying every column the query reads (as SQLite's AUTOMATIC COVERING
  INDEX, extras in table order) and lookups at any table size made
  tools/probe_join_order.py worse (12/13/17 -> 18/14/20 order differences
  of 240); SQLite's extra-column order or its choice to scan small inner
  tables differs. Not committed.
- embed: a cache of recent embed(text, model, purpose) results (LRU,
  bounded bytes): a pure function, so repeated query texts (an agent's
  hybrid query embeds its text once per CTE; retries) cost nothing.
  Measure on hybrid (each query text is embedded before in the bench's
  check step, so report it honestly) and on a no-repeat workload.
- embed: AMX bf16 tiles (this Xeon has amx_bf16/amx_int8; Linux needs
  arch_prctl(ARCH_REQ_XCOMP_PERM)) or AVX512-BF16/VNNI int8 weights: SPEC
  allows cosine ≥ 0.99 per vector (0.995 average), so bf16/int8 products are
  admissible; the f32 AVX2 kernel is already ~63% of its FMA peak, so only
  narrower numbers can make minilm much faster. An exploration item.

- **Plan for the exploration from 2026-12-19 16:51 UTC: area vector_index**
  (full bench now: vec_index_query 2.4–2.9 s / 100 q, filter50 1.1–1.3 s,
  filter1 0.42–0.52 s, hybrid 1.3–1.4 s; the flat scan reads 300 MB per
  query at ~18 GB/s). Methods plug into vecscan.c scan_vec_topk, which
  then gets candidate rows from the index instead of scanning; the
  executor re-ranks exactly as now. Approaches:
  1. `ivf`: k-means (√n ≈ 450 lists, a few Lloyd rounds on a sample) at
     CREATE VECTOR INDEX; each list keeps its row positions AND a
     contiguous copy of its vectors (f32, maybe f16); a query scores the
     centroids, scans the nprobe best lists (nprobe chosen for ≥ 0.95
     recall, adaptively: stop when the next centroid is farther than the
     current k-th distance allows), re-ranks exactly. Inserts go to the
     nearest list. Strength: simple, cache-friendly, cheap inserts and
     filters (scan lists, test WHERE on the candidate rows; fall back to
     the flat path when the filter keeps few rows). Weakness: recall
     depends on nprobe; build is k-means time (must stay ≲ 2 s for 200k).
  2. `hnsw` graph (M = 16, ef ~ 64): best recall/latency for unfiltered
     queries; slow to build (200k × 384 ~ tens of seconds on 2 cores),
     memory heavy, filtered search is awkward. Likely second.
  3. Unusual: `sq8` / `bin`: no clustering, but a compact contiguous copy
     (int8 per dimension with a per-vector scale, or 1 bit per dimension)
     scanned in full with SIMD, the best few hundred re-ranked exactly
     with a rigorous bound (exact results possible: see the f16 note
     below). 1-bit: 48 bytes per vector = 9.6 MB per scan (~1 ms) +
     re-rank; recall is the risk without the bound, exactness with it.
  4. IVF + 1-bit codes inside lists (IVF-RaBitQ-like) as a later combo.
  5. (refined 2026-12-19 16:00) `ivf` made exact: unit-normalized copies
     (cosine = monotone in L2 of unit vectors), per-list radius r_j (max
     member distance to the centroid); scan lists in order of the lower
     bound d(q, c_j) − r_j and stop once that bound exceeds the current
     k-th distance (+ a float slack): results identical to flat (recall
     1.0 by construction, also for out-of-distribution queries such as
     the hybrid's real embed() queries against the bench's clustered
     vectors: those just scan more lists). WHERE is tested per candidate
     row before it enters the heap, so filters need no separate path;
     a 1% filter scans lists until k matches are found — compare with
     the flat filter-first path and switch by measured cost. The bench
     data is 300 clusters (tests/bench.py helper `gen`), so √n ≈ 450
     lists should prune well; real data decides nothing here.
     Index upkeep: entries keyed by rowid (rows are in rowid order now),
     synced by a merge walk when Table.version changes (new rows go to the
     nearest list, changed Row pointers are re-placed, missing rowids are
     removed).
  Build 1 first (≈2 h to a measured version), then 3; persist the index
  in the file (or rebuild lazily on first use, which the open benchmarks
  do not touch: they use the SQL database).
- Hybrid at full size (2026-12-19 12:00, 200k docs, 30 queries,
  tools/hybrid_parts.py --n 200000): vector top-50 2.7 s, keyword 0.13 s,
  embed 0.16 s, outer join loop ~1.1 s before the semi-join filter
  (now ~0.1 s). After the vector pushdown + threads hybrid is 1.4 s, most
  of it the vector top-50: an index (IVF) on hdocs.emb is the next step.
- Expr is 408 bytes, 184 of them the embedded FtsMatchCache (Expr.fts_store)
  that only EX_MATCH nodes use: allocate it in the statement arena at bind
  (bind has no arena today: give BindScope one, or let the parser allocate
  it for MATCH and `t = q` nodes) → Expr ~224 bytes, a smaller AST for
  every query. Speed step 2026-12-19 after two-MATCH AND: Expr 392 → 408
  bytes, quick hybrid medians of 6 before/after 0.212 → 0.224 s, then with
  the comb fields moved behind one pointer 0.203 → 0.214 s (noise ±10%).
- Keyword per-row tests (2026-12-19): with the forward index + top-k,
  `common NOT word` queries still spend ~2000 instructions per candidate
  in phrase_at/node_match/tree_hits (each a loop over the row's tokens,
  ~6 passes per row). Per-term position bitmasks per row (u64 per column
  for <= 64 tokens) would turn phrase tests into AND/shift/popcount.
  Block-max WAND would skip candidates but needs tf + doc length bounds.
- Vector scan floor (2026-12-19, 2 cores Xeon @ 2.30GHz, aligned 307 MB
  f32 array): 10.4 GB/s one thread (29.5 ms), 17.8 GB/s two (17.2 ms).
  The pushdown is near that (exact query ~25–30 ms at 200k × 384). Only
  fewer bytes help now: a f16 copy (half the bytes; per element error
  <= 2^-11 |a_i|, so |a·q error| <= 2^-11 Σ|a_i q_i| <= 2^-11 |a||q|: a
  rigorous bound on the cosine distance of ~5e-4) scanned first, then the
  exact f32 distance for every row whose lower bound is within the k-th
  upper bound: exact results, ~2x less memory traffic; int8 with a
  per-vector scale (bound (s_a/2)·||q||₁, looser) 4x; IVF for the index.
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
- Filtered vector search (2026-12-19, dropped attempt): evaluating simple
  WHERE terms (`col op const`, BETWEEN, AND) with value_compare instead of
  the evaluator in vecscan's phase 1 changed nothing (filter50 1.38/1.46
  → 1.47/1.47 s, filter1 0.49/0.85 → 0.50/0.61 s): the phase touches one
  ~1.6 KB row block per row (the vector sits inside the row), so 200k
  cache misses (~10 ms/query) dominate. Vectors in their own block per
  column (rows small, ~100 B) would make that phase ~10x cheaper.
- Short-query embed kernel (2026-12-19, dropped): for T <= 8 tokens one
  output at a time with T accumulators (each weight row read once instead
  of ~3 times for a 9-token query): 4.2–4.5 → 6.5–6.7 ms per query
  (worse; the accumulator array likely stays in memory without full
  unrolling, and the 4×2 kernel's load reuse matters more than weight
  passes, which come from L3 at this size).
- Short-query embed (2026-12-19 callgrind, 2.30 GHz): ~22M instructions
  per 6-word query, 86% in linear_range, ~2.6 ms of FMAs, but 5–6 ms wall:
  one forward pass streams all ~90 MB of f32 weights once (each used by
  only ~9 tokens), so embed_query is weight-bandwidth bound. bf16 weights
  halve that, int8 quarter it (embed_query and open_embed both gain).
- Embed on this CPU (Sapphire Rapids: avx512_bf16, avx512_vnni, AMX bf16
  and int8 tiles): f32 matmuls run at ~94 GFLOP/s (62 s for the full
  2000 texts of ~130 tokens, ~2.9 GFLOP each); bf16 weights with
  _mm512_dpbf16_ps (2x the FMAs per instruction) or AMX tiles (needs
  arch_prctl(ARCH_REQ_XCOMP_PERM) via syscall) could give 2–10x;
  stage 7 cosines are all 1.00000 now, the limit is 0.99 / 0.995 avg.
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

## vector_scan: top-k pushdown (vecscan.c)
Idea: `SELECT … FROM t [WHERE …] ORDER BY vec_distance_cosine|l2(col,
const) LIMIT k` computes the distances of the WHERE-kept rows in one tight
loop with the same functions as the SQL calls (bit-equal), keeps the rows
whose distance is <= the k-th smallest (ties kept) in scan order, and the
executor re-evaluates and sorts only those. WHERE runs in the main thread
(phase 1), distances on all cores (phase 2, >= 16k rows per thread).
Anything unusual (NULL / zero / wrong-sized vectors, errors) leaves the
plain scan to report or order it.
Results (2026-12-19, 2 cores Xeon @ 2.30GHz, full bench, 2 alternations
before/after): vec_exact 0.60/0.59 → 0.30/0.24 s, vec_index_query
6.70/6.35 → 2.86/2.39 s, vec_filter50 2.23/2.02 → 1.12/1.31 s,
vec_filter1 0.54/0.58 → 0.52/0.42 s, hybrid 2.33/2.37 → 1.27/1.44 s.
One thread only (before threads): vec_exact −13%, vec_index_query −20%.
Computing the query's norm once (two dot products per row instead of
cos3's three) was within noise: the scan is memory-bound.
Strengths and weaknesses: exact, no extra memory; still reads every
vector (300 MB per query at full size).
Decision and reason: default; it is also where vector index methods
(IVF) will plug in.

## text_index: forward index and top-k (fts_index.c, fts_match.c)
Idea: the posting index also keeps every row's tokens as term ids
(column by column); MATCH, bm25 and the top-k loop test rows from those
ids (query terms resolved to ids or, for prefixes, id bitmaps) instead of
tokenizing each candidate twice. The index pins its rows (Row.refs), so a
row it knows can't be freed and an append-only change (memcmp of the row
pointers) only adds the new rows; exec.c calls it after INSERT so the
work happens at insert time. `MATCH const ORDER BY rank LIMIT k` scores
all candidates in fts_match_topk and passes only those that can reach the
first k (ties kept) to the executor.
Results (2026-12-19, 2.30 GHz, full keyword bench 200k docs / 200
queries, medians of 3): 2.17 s → 0.85 s (forward index) → 0.31 s
(top-k); SQLite's FTS5 in-process on the same queries: 1.12 s.
tools/probe_fts_topk.py: identical to MINIDB_TEXT_INDEX=scan.
Decision and reason: default.

## join: semi-join filter (access.c access_plan_semi)
Idea: in a join, a WHERE AND-term `l1.x IS NOT NULL OR l2.y IS NOT NULL`
over levels whose ON has `colk = col0` can only hold for level-0 rows
whose key one of those levels holds: hash sets of the levels' key values
(numbers only, so equality is plain numeric equality) filter level 0
before the nested loops.
Results: outer hybrid join (200k rows, two 50-row CTEs) 48 → 9.5 ms per
query; full hybrid 4.19 → 2.75 s (medians of 3). tools/probe_semi.py:
equal to sqlite3.
Decision and reason: default.

## vector_index: ivf
Idea: an inverted file over unit-normalized vectors (cosine is monotone in
their L2 distance) searched exactly: lists in order of d(q, c) − radius,
members sorted by their distance r to the centroid so only those with r in
[d(q, c) − K, d(q, c) + K] (K = current k-th distance as L2) are tested;
stop when the next list's bound exceeds the k-th distance. Answers are
the flat scan's by construction (tools/probe_vec_index.py compares).
Results (2026-12-19, 2 cores Xeon @ 2.30GHz, 200k × 384 clustered bench
data, full bench, same run): build 0.64 s; 100 queries 0.126 s (flat
2.89 s); filter50 0.051 s (flat 0.98 s); filter1 → scan; hybrid → scan.
Steps that mattered: nlist √n → 2√n (20k rows: every query fell back to
the scan with √n, as 300 true clusters > 141 lists); exact placement of
200k rows made the build 4.5 s, coarse groups (√nlist, 3 probed) 1.8 s,
but mis-placed rows inflated list radii (313 lists, 64k rows tested per
query) until the per-member annulus test (5k rows), then k-means rounds
through the same coarse placement + dot4 batching: build 0.6 s, ~1.8k
rows tested per query. Early fallback: estimating the remaining rows at
the first k found sent in-distribution queries to the scan (2 s); the
estimate now runs only after n/16 rows were tested.
Strengths: exact, 20x faster on clustered data, cheap incremental upkeep
(merge walk by rowid, sorted inserts into lists). Weaknesses: build time
(0.6 s), no gain for queries far from all clusters or selective filters
(both fall back to the parallel scan), memory 8 bytes per row + lists.
Not yet: persisted lists (rebuilt on first use after reopen), DESC
orders, parallel list scanning, an approximate (nprobe) variant.
Decision: new default (better than flat overall; flat kept).

