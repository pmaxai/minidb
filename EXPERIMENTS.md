# Experiments

| Area | Method | Status | Key numbers | Branch or commit |
|---|---|---|---|---|
| distance | avx2_f32b (cosine and L2: f32 FMAs over blocks of 32, blocks summed in f64) | default (if CPU has AVX2) | quick, medians of 3 vs avx2_f64: vec_exact 0.045 → 0.036 s, vec_index_query 0.267 → 0.211 s, vec_filter50 0.083 → 0.031 s; L2: 120 queries over 20k×384 incl. load 803 → 516 ms; distances within 8e-9 relative | main |
| vector_index | ivf: ~2√n k-means lists (rows placed via coarse groups, or on AMX tiles against every centroid; far queries detected before reading rows), members sorted by distance to the centroid; exact search in lower-bound order with list and annulus (triangle-inequality) pruning; WHERE per candidate, filter-first scan under 20% selectivity, early fallback for far queries | kept (default before 2026-12-21; ivf_est is this at recall 1) (2026-12-19) | full, same run vs flat: build 0.002 → 0.64 s, vec_index_query 2.89 → 0.126 s, filter50 0.98 → 0.051 s, filter1 0.38 → 0.28 s (scan), insert 0.14 → 0.11 s, hybrid 1.57 → 1.51 s (its real-text queries are far from the bench's clusters: scan); recall 1.000; 2026-12-20 build: argmax folded into the AMX write-back + AVX2 Lloyd sums: CREATE VECTOR INDEX 200k medians of 6 0.272 -> 0.220 s ; 2026-12-20: list-ordered int8 copies (vec_index_query ~0.021 -> ~0.018 s, build +7%) | exp/vector_index-ivf |
| vector_index | how the lists are read and filled: groups of lists share a bound (ivf_groups.c, ivf_est_groups.c, 2026-12-23), a row's place found by groups is checked without AMX (ivf.c assign_run), first codes scanned by tables of partial sums without VPOPCNTDQ (ivf_bits.c bits_scan_cols, 2026-12-24) | default | details: "Rows put together" at the end; hybrid 0.096 -> 0.014 s without tiles | main |
| vector_index | ivf stored in the file (ivf_file.c, vec_cold.c, 2026-12-21): centroids, member rowids and distances (15 MB per 1M rows; no vectors, no codes), written once; later changes found by the births of the table's pages; searched without reading the table (exact, rows fetched by rowid; since 2026-12-29 by what the stored codes say for certain, below), or loaded instead of clustering again | default | 1M x 384 in a 2 GB file, fresh process: first search 4.2 s -> 0.025 s, 50 searches 4.2 -> 0.48 s (~9 ms each, 3400 rows looked at); search with the table read 4.1 -> 3.1 s | main |
| vector_index | ivf_est: the ivf lists read in the order of what may be in them; below recall 1 the search stops when the nearest rows expected in the unread lists (from the spread of rows around their centroids in the direction of the query) are fewer than a quarter of what the target allows; rows judged by short codes first (1 bit per dimension, then 3: 64 + 128 bytes for 384 dimensions, ivf_bits.c) | kept (default 2026-12-21 to 2026-12-22) | full, medians of 5 alternating runs against ivf: hybrid 0.30 -> 0.074 s, vec1m_r95 0.032 -> 0.021, r99 0.033 -> 0.021, r99_f10 0.042 -> 0.028, vec_index_query 0.026 -> 0.021, build equal; tools/probe_recall.py: 537 of 540 groups of queries on random data at the target | main |
| vector_index | ivf_rank: the ivf_est lists read as far; below recall 1 without a filter the codes' error bounds scaled by a factor calibrated per target on 40 rows as queries (at CREATE for 0.95/0.99, k 10), the k-th distance from the estimates, rows ranked by their 3-bit estimate, exact distances for the best 3k+10 (5k+20 at 0.99) and then for the others whose bound is within the exact k-th | default (2026-12-22 08:10 UTC) | 1M bench, A/B vs ivf_est, medians of 3: vec1m_r95 0.017 -> 0.012 s, r99 0.019 -> 0.014, filters, exact, hybrid, vec_index_query equal, build 1M 0.043 -> 0.128 s, 200k 0.019 -> 0.048 (calibration); CPU per r95 search 240.7 -> 215.9 us (refined 1076 -> 468, exact 115 -> 40); probe_recall 120 groups 0 below target | exp/vector_index-rank |
| embed | bert_amx: linear layers and attention (QKᵀ, PV) on AMX tiles in bf16 with f32 sums (weights packed once at load on all cores, activations rounded per product, AVX-512 softmax), the rest f32; bert_f32 when the CPU has no AMX-BF16; 64-byte aligned buffers, texts batched ~512 rows per pass | kept (default 2026-12-19 to 2026-12-21; takes over where 8 bits are too coarse for a model) | 20:00 aligned buffers + batches: quick embed_docs_minilm 0.615/0.593 → 0.530/0.498 s; full, 2 alternations vs bert_f32: embed_docs_minilm 55.9/53.4 → 7.05/6.86 s, embed_query 5 → 2 ms, open_embed 13–16 → 18–21 ms (packing ~5 ms), hybrid 1.16/0.96 → 0.87/0.96 s; stage7 worst cosine 0.99997 (f32 1.00000); 2026-12-20: polynomial GELU, cubic 2^x softmax, transposed K packing, fused residual+layernorm: full embed_docs_minilm alternated 5.38/5.38 -> 4.70/4.61 s, worst cosine 0.99997 | exp/embed-amx |
| embed | bert_amx8 (mat8_avx512.c, bert8.c, 2026-12-21): weights and inputs in 8 bits on AMX tiles, the few large inputs cut off and multiplied in 16 bits, GELU straight into unsigned bytes; attention in bf16 with queries as columns; a longer single text shared by rows | default (2026-12-21) | embed_docs_minilm 5.8 → 2.9 s; a statement embedding a text of 3 / 20 / 60 / 200 words 1.04 / 1.47 / 2.98 / 12.5 → 0.61 / 0.84 / 1.26 / 4.6 ms; first embed() of a process 17 → 11 ms; stage 7 cosines worst 0.9974, average 0.9996. (bert_amx_int8, 2026-12-19: the same without cutting off, worst 0.9900: dropped) | main |
| embed | bert_int8 (mat8_avx512.c, mat8_avx2.c, mat8_neon.c; 2026-12-22): bert_amx8's 8-bit products without tiles: AVX-512 VNNI, AVX-VNNI, AVX2 (weights scaled by their largest pair of neighbours, so 16 bits never overflow), NEON dot products; attention in f32, queries as columns | kept; what bert_amx8 is on processors without AMX (before: bf16 or f32) | one machine, 400 texts of 100 words / of 3-8 words (whole process, medians of 7): tiles 638 / 218 ms, VNNI 1402 / 185, AVX-VNNI 2093 / 245, AVX2 3365 / 323, bf16 without tiles 7882 / 984, f32 11373 / 1161; worst cosine 0.9978 / 0.9973 / 0.9969 (VNNI / AVX-VNNI / AVX2) | main |
| embed | static (model2vec mean of rows); 2026-12-20: an INSERT's texts on two threads (prefetch), f32 row sums (AVX-512/AVX2), word-wise hash_bytes | default for potion | embed_docs_potion 0.01 s; 2026-12-20: full embed_docs_potion medians of 3 alternated 0.042 -> 0.033 s (+ SQL text speedups: 0.027 s in the full run) | main |
| access path | rowid binary search for WHERE ipk = const (hit = the row; miss needs ordered rows); column index: row positions sorted by index columns + rowid, lazily built, invalidated by Table.version; 8-byte order-keeping key prefixes beside the positions (binary search and build sort read rows only on equal prefixes); CREATE INDEX keeps the other indexes built | default | quick pk_lookup 9.4 → 0.014 s (5000 q; 2.52 s with an O(n) order check per query); quick index_lookup 16.6 → 0.040 s (5000 q); full index_lookup 0.97/1.08 → 0.70/0.54 s (2026-12-19: a second CREATE INDEX had invalidated the first, so the bench's first lookups scanned and rebuilt) | main |
| access path | indexes stored in the file (2026-12-21 to 23): column indexes (colidx_file.c), those on expressions, with a collation or a WHERE (cold_index.c), exact ends of a run by its rows (cold_edge.c) | default for tables not in memory | details: "Rows put together" at the end; 1M rows, a process per query: a row by an indexed value 2-5 ms | main |
| filter_scan | columns: contiguous numeric copies of columns (kind byte + 8-byte number per row, blocks of 4096 rows brought up to date on first read, rows referenced); WHERE's leading `col op number` terms pick the rows of a scan block by block, the vector top-k's WHERE pass and the semi-join level-0 list read them; WHERE still runs on the rows found | default (2026-12-19) | full, 2 alternations vs rows: vec_filter1 0.29/0.21 → 0.047/0.040 s, hybrid 0.90/1.07 → 0.62/0.74 s, the rest within noise; 1M rows `count(*) WHERE a = 7` 21 → 2.3 ms, `WHERE a < 3 AND b > 1000` 26 → 4.1 ms, `LIMIT 3` 0.1 → 0.2 ms | exp/filter_scan-columns |
| join | index nested loop: per level rowid / column-index lookup from ON (+ WHERE if not LEFT), level 0 rowid ranges (access.c); plain nested loops stay for levels without a usable term (kept; join3 > 60 s without the index loop) | default | quick join3 timeout (>60 s) → 0.020 s (20 q); group_by now runs: 0.032 s | main |
| join | loop order by the tables' real sizes (joinown.c, 2026-12-23; for plain rows sorted as SQLite's loops give them, 2026-12-25), the first rows of the table that ORDER BY … LIMIT names lead (lead.c) | default | details: "Rows put together" at the end; posts with their number of comments, newest 20: 115 -> 0.9 ms (sqlite3 82) | main |
| join | loop order and access of each table from a model of SQLite's planner (joincost.c, 2026-12-22): costs as 10·log2, best partial orders by level, sorting included; stored subqueries by the rows SQLite expects of them (access_expected, 2026-12-23: GROUP BY 100, DISTINCT an eighth, LIMIT n, UNION the sum), before a million each; replaces scoring every permutation of up to 4 inner tables | default | same order of rows as sqlite3 where SQL leaves it open: 79.5 / 87.6 / 67.0 -> 100 / 99.8 / 100% (probe_row_order); LEFT + INNER joins x3-10 | main |
| sort | presorted scan: index/rowid order matches ORDER BY → stop after offset+limit rows; scans over position lists prefetch the row pointer 16 and the row block 8 entries ahead | default | quick range 0.45 → 0.04 s; full range (half of them aggregate ~3500 rows found by the index) 0.84/0.98 → 0.32/0.15 s with prefetch (2026-12-19) | main |
| storage | shared (format 2, 2026-12-21): copy-on-write pages in one mmap, several processes (fcntl locks past 2^61), snapshots = pinned generations, tree entries with row counts and generations (a commit applies only the change log, readers catch up on changed subtrees only), tables read on first use, rows shared between table versions in O(1) (rows.c) | default | full bench alternated with format 1 (2 cores Xeon 2.10 GHz): pk_lookup 0.306 -> 0.221, single_inserts 1.396 -> 1.190 s, vec_index_build 0.27 -> 0.285 s, the rest equal; open of a 1M-row file 2 ms | exp/storage-shared |
| row_write | cells (store_write.c, 2026-12-23): a commit encodes a changed row that fits a leaf as the finished leaf cell, which the tree takes as it is (one reserve, no malloc, copy and free a row) | default | COMMIT of 1M rows 0.258 -> 0.189 s; load_rows 0.530 -> 0.429 s (medians of 7 in turn; best 0.499 -> 0.384); the file is the same byte for byte | main (exp/row_write-cells) |
| statements | all methods but serial: also on tables that are still in the file (store_all_steady, 2027-01-02) | default | opened file, 200,000 rows: vector search 1,053 -> 508 us (in the file), 355 -> 173 (in memory), hybrid 661 -> 323 | main |
| statements | batched (pipeline.c, 2026-12-23): ahead, and the answers of SELECTs that run side by side are handed to the client in batches (more the longer the statements take, never while a core is free) | default | the 12 vec1m searches x1.02-1.45 (r95 0.0069 -> 0.0063 s, exact_f10 0.0107 -> 0.0074), keyword, hybrid, range, join3, loads the same within +-10% | exp/statements-batched (f8ac4c2) |
| statements | ahead (ahead.c, 2026-12-23): parallel, and the next two waiting statements of 4 KB or more that are not SELECTs are parsed by a second thread while one runs | kept (default before 2026-12-23 13:00) | load_rows 0.603 -> 0.498 s (medians of 9 in turn; best 0.509 -> 0.447); the same load in memory 0.327 -> 0.198 s; nothing else changes | main (exp/statements-ahead) |
| commits | wide (commits.c, 2026-12-24): as grouped, and a group that holds back fewer than 32 answers lasts up to 100 ms, of statements of up to 20 ms and 1 MB of text each | default | medians of 9 in turn, twice: vec_index_insert 0.056 -> 0.041 and 0.046 -> 0.039 s, embed_docs_potion 0.051 -> 0.041 and 0.053 -> 0.046, single_inserts the same | exp/commits-wide (a8ad38e) |
| vector_text | digits (vecfmt.c, 2026-12-24): the digits of a 32-bit float from 128-bit integers instead of printf and strtod, the same bytes | default (before: printf, kept) | `SELECT v` of 5,000 x 384 0.336 -> 0.101 s, `vec_to_json(v)` 2.76 -> 0.16, 200 searches that return vectors 0.327 -> 0.230; embed_query_potion 0.102 -> 0.077 ms, minilm the same | exp/vector_text-digits (0b661c1) |
| embed_queries | together (embed_ahead.c, 2026-12-25): the texts of embed() calls in SELECTs that wait side by side are made in one batch by the first that asks, the other threads help | default (before: single, kept) | embed_query_minilm, median of 21: 0.51 -> 0.32 ms a query; 2,000 queries in a process 0.72 -> 0.45 s; 200 searches by a new text 0.127 -> 0.095 s | exp/embed_queries-together (4764de2) |
| list_codes | centred (ivf_lists.c `ivf_centre_row`, ivf_search.c, vcache_scan.c `vcache_bound_centred`, 2027-01-02): what a row's int8 codes miss is split along its list's centroid (known when the copy is made, 4 bytes in a gap) and across it; the query's part along the centroid costs a product a list, and the bound (still certain) narrows from \|q\|\|e\| to the product of the parts across | default (before: int8, kept) | exact distances a search at 1M rows 156 -> 77, cat < 50 125 -> 36; time of an exact search x1.25 / 1.27 / 1.27 / 1.02 (all, 50%, 10%, 1% kept; ARM64), x1.1-1.2 on x86-64 (explorer); vec1m_scan 6.8 -> 5.5 ms, vec1m_exact 6.3 -> 5.2 | exp/list_codes-centred at 8213a43 |
| worker_wake | early, apart (pipeline.c `wake_apart`, `pipeline_look`, 2027-01-02): before the first statement of a run after a wait for input, every sleeping statement thread is sent to a core of its own (its affinity, which it takes back when it runs); early also runs the first statements of a process side by side at once, none timed alone first | kept (default: kernel; to be measured again on an x86-64 virtual machine, where the explorer has x1.1-1.6) | ARM64, 2 cores: the first block of a process 1.15 (kernel) / 1.20 / 1.14 ms, all benchmarks x0.98-1.03: nothing gained or lost, the kernel places the threads right there; explorer, Xeon under KVM: 1.96-2.22 / 1.83-2.07 / 1.67-1.80 ms | exp/worker_wake-apart at ae543bb |
| vector_index | filtered searches below recall 1 begin with an exact search of the lists (ivf_search.c `exact_search`, ivf_rank.c `ivf_first_depth`, 2027-01-02): only where the index has measured on its own rows that nearly all queries find k / share rows within ten lists, and given up when the first lists say otherwise | default (before: by the estimate at once; `MINIDB_IVF_FIRST=codes`) | ARM64, medians of 5: vec1m_r95_f1 4.5 -> 2.5 ms, r99_f1 4.6 -> 2.5, vec_filter50 3.2 -> 2.4, r95_f10 / r99_f10 x1.09 / 1.12, recall 1; less clustered data: as before or up to x1.35; measuring 0.6 ms | main |
| index_numbers | idle (vclusters.c, vindex.c, ivf_rank.c ivf_ahead_*, 2026-12-25): what CREATE VECTOR INDEX measures on a bulk load's lists is measured when no input has come for 100 ms; kept only if the index would measure the same on the same rows | default (before: create, kept) | 200,000 x 384, a pause of 0.5 s after the load, medians of 7: the statement 43.1 -> 1.4 ms; without a pause 45.2 / 42.2; the same answers | exp/index_numbers-idle |
| first_use | ahead (colcopy.c, exec.c, 2026-12-25): the column copies of large tables are made when no input has come for 100 ms after rows changed; rows appended in rowid order are known to be in order from the first one | default (before: lazy, kept) | group_by 0.078 -> 0.038 s, range 0.028 -> 0.022, load_rows and lookups the same; the first lookup by rowid after a load 9.6 -> 0.5 ms (explorer) | exp/first_use-ahead (33ef9c0) |
| statements | prepared: the syntax tree is kept as an image and put back before each run (prep.c); requests of the usual shapes read without a JSON tree; `SELECT cols FROM t WHERE id = n` answered without planner or bound expressions (keyed.c); INSERT with `many` run as one multi-row INSERT; answers of instant statements written together | default (2026-12-21) | 300k lookups in 1M rows incl. ~0.17 s load: prepared 1.07 -> 0.31 s, as text 0.96 -> 0.52 s (2.4x per lookup); 100k rows by `many` 0.23 -> 0.045 s, 5000 vectors 0.35 -> 0.085 s; server 290k -> 490k lookups/s, 8 clients 650k -> 1.18M/s | main |
| server | thread per connection, tables shared as immutable versions, commits grouped: one writer at a time builds on the newest (not yet synced) state, a flusher writes all waiting ones with one fdatasync; each waiter has its own condition variable and is woken only when its turn comes; 2026-12-21: while commits follow each other, the hub's thread writes and sends the answers, sessions do not wait | default | 8 clients: 512k-590k lookups/s (3.2x one client), 12.4k commits/s (2.4x one client's 5.1k; CPU-bound: ~70 us server + ~60 us client per commit on 2 cores); 2026-12-21: 15.9k → 18.4k commits/s (21k over 32,000 commits); broadcasts and shared condvars before: 10.7k commits/s, 92 us per commit | exp/storage-shared |
| storage_read | partial (cold.c, 2026-12-21): a table still in the file enters FROM as a stand-in that gets only the rows that can matter (rowid terms, LIMIT, joins by rowid of few rows, min/max of the rowid), or passes the whole table through in blocks once without keeping it (unused columns not decoded, texts used in place in the mapping) | default | fresh process, 1M rows / 1.4 GB file: `WHERE id BETWEEN` 800 -> 5 ms (process start included), join by rowid 2.1 s -> 5 ms, full aggregate 0.95 -> 0.36 s and 1061 -> 0 MB own memory, GROUP BY 0.13 s; first vector search over 1M x 384 (no stored index) 4.2 -> 0.59 s; single INSERT / UPDATE / DELETE by rowid (cold_write.c) 750-930 -> 6-9 ms | main |
| text_index | postings: term → ascending row positions (any column) + forward index (each row's tokens as term ids; rows pinned by refs; new rows appended at INSERT) (fts_index.c); `t MATCH const` narrows the scan to the candidate rows (AND = intersect, OR = union, NOT = left, NEAR = all phrases), which MATCH still tests exactly; bm25 n_p = posting count for one-word phrases, else candidates tokenized | default | quick keyword 1.00 → 0.045 s, hybrid 0.90 → 0.72 s (2 runs each, 2 cores Xeon @ 2.10GHz, 2026-12-19); fts_matchdiff (--bm25, 3 tokenizer specs) identical to scan | main |
| text_index | postings stored in the file (fts_file.c, fts_cold.c, 2026-12-21): per word varints of row gaps, counts and places, row lengths, rowids; a search in a process that did not read the table loads the query's words into a small index with the whole table's statistics and reads only the rows of the answer | default for tables not in memory | one process per query, 200,000 documents: `ORDER BY rank LIMIT 3` 554 → 8 ms, a phrase 485 → 9, `count(*)` of 55,000 matches 542 → 10; one INSERT per process 0.8 s → 2 ms; the file grows by 50% | main |
| vector_scan | clusters: bulk loads (16384+ rows) also make the lists of an ivf index (vclusters.c); exact searches without an index walk them (cosine), all rows only for queries far from every cluster; CREATE VECTOR INDEX takes them over; else as sq8 | default (2026-12-21) | full, one run each: vec_exact 0.027 -> 0.003 s, vec1m_scan 0.80 -> 0.033, vec_index_build 0.33 -> 0.019, vec1m_build 2.5 -> 0.043; loading 200k x 384 +12%, 1M +30% | exp/vector_scan-clusters |
| vector_scan | sq8: int8 copy of the column (per row: scale, exact error norm; built on first use or by a bulk INSERT, kept in the Table, rows re-coded when their Row changes) scanned for rigorous [lb, ub] distance bounds (AVX2/AVX-512/VNNI dots), only rows with lb ≤ k-th smallest ub get exact distances (vcache.c); on VNNI processors a 4-bit copy filters first (MINIDB_SQ8_NO_4BIT=1: off) | default (2026-12-19) | 20:30: 4-bit first filter: full vec_exact 0.069 → 0.030 s (bulk-load coding before: 0.123 → 0.081 s); before: full, 3 alternations, medians vs f32: vec_exact 0.264 → 0.148 s (cache build ~50 ms included), hybrid 1.83 → 1.33 s, ivf benches unchanged; 100 queries over 200k×384 ~26 → ~9 ms each; ~200 of 200k rows re-ranked; answers identical (probe_vec_index --area vector_scan) ; 2026-12-20 4-bit pass 16 rows at a time (transposed sums, AVX-512 bounds): vec_parts exact 35.7 -> 30.3 / 23.0 -> 21.9 ms | exp/vector_scan-sq8 |
| vector_scan | f32: top-k pushdown: `ORDER BY vec_distance_*(col, const) LIMIT k` distances in one loop, all cores (vecscan.c), executor re-ranks the k (+ties); + software prefetch (row headers 32 rows ahead, all vector lines 8 rows ahead) | default | full, 2 alternations: vec_exact 0.60 → 0.27 s, vec_index_query 6.5 → 2.6 s, filter50 2.1 → 1.2 s, hybrid 2.35 → 1.36 s (default before 2026-12-19, now method f32, also below 16384 rows). Prefetch (2026-12-19, 2.30 GHz): 100 exact queries over 200k×384 in memory, middles of 4: 2.9 → 2.3 s (prefetch distance 4: 2.6 s); quick middles of 3: vec_exact 0.025 → 0.018, vec_index_query 0.090 → 0.064, filter50 0.033 → 0.029 s; + row headers 16 ahead in the WHERE pass: 100 queries `WHERE cat < 50` over 200k×384, medians of 5: 2.52 → 2.11 s; + numeric fast path for `col op number` AND chains (stored numbers compared directly, other rows evaluated): `cat < 50` medians of 3 2.38 → 2.08 s, 400 queries `cat = 7` medians of 4 3.16 → 2.40 s (an earlier attempt without prefetch gained nothing: row misses dominated) | main |
| sort | keysort.c (2026-12-23 16:50 UTC): 8-byte prefixes of the values from the left (the next 7 bytes of longer texts, then the next column), each by a stable LSD radix sort over the bytes that differ, comparisons only for close reals, large integers, vectors and 63+ equal bytes; ORDER BY … LIMIT above 256 (since 24 Dec also of plain columns above 3) keeps up to 2 k rows and cuts them down to k instead of a heap | default for column indexes, ORDER BY, groups, windows (before: qsort / merge sort by comparison) | 600k rows, CREATE INDEX and first lookup: integers 86 -> 32 ms, times 442 -> 130, (small int, time) 387 -> 118, reals 203 -> 47 (sqlite3 186-363); 300k rows ORDER BY … LIMIT 1 OFFSET 299999: 265-633 -> 27-113 ms (sqlite3 402-719); 200k groups 118 -> 45 | main |

Status is one of: default, kept, dropped, in progress.

## Smaller entries (rows moved out of the table above)

| Area | Method | Status | Key numbers | Branch or commit |
|---|---|---|---|---|
| embed | bert_f32 (AVX2 4×2-blocked matmul, big products split over 2 threads) | kept (default before 2026-12-19) | quick embed_docs_minilm 13.0 → 8.0 s (200 texts), embed_query 5 ms | main |
| statements | awake: threads that spin between blocks, so that both cores begin each one (the explorer's experiment, 2026-12-24) | dropped | no benchmark faster beyond the noise, vec_index_build 0.037 -> 0.046-0.052 s | exp/statements-awake (nothing merged) |
| input_wait | light (the explorer's experiment, 2027-01-02): the main thread waits for input in steps of 50 us, so its core stays awake | dropped | `SELECT 1` after a pause 0.28-0.35 -> 0.12-0.15 ms, but vec_index_query x0.94, vec_filter50 x0.88, vec_filter1 x0.90 where another process was busy until the block came, as in a scoring run; 8% of a core while waiting | exp/input_wait-light (nothing merged) |
| branch_pages | page owner + birth per page allocated in the session; a branch frees eagerly the pages it wrote after its last fork (pager_set_owner), the rest leaks until the sweep (dropped first try: keep all pages while 2+ branches exist, sweep at open, d06643d) | default | 2000 single-row UPDATEs on a branch of a 0.5 MB file: keep-all 0.52 → 25.1 MB, 0.50 s; default 0.52 → 1.01 MB, 0.27 s (2 cores Xeon @ 2.10GHz, 2026-12-19) | main |
| text_index | scan: MATCH tokenizes each row's indexed columns per query and tests the query tree (fts_match.c; token scratch reused per row); bm25/rank add one more tokenizing pass per query (IDF) | kept (MINIDB_TEXT_INDEX=scan) | quick keyword bench (50 × ORDER BY rank LIMIT 10, 20k docs): 1.50 s → 1.08 s with the ASCII fast path in unicode61 (2026-12-19, 2.10 GHz); ~70% of the time is tokenizing | main |
| embed | a short text as one job of the threads (bert8.c `encode_short`): they share the outputs of every product, a head's queries, keys, values and attention are one thread's, and they meet after each of the 4 steps of a layer in a counter; who comes last does what lies between two steps. Before, each step was a job of its own (30 a text) (2026-12-28) | default | one `embed()` at a time, medians of 900, alternately: 3 words 0.353 → 0.331 ms, 6 words 0.376 → 0.358, 20 words 0.543 → 0.537; four processes on the two cores 1.5 → 1.1 ms; the same bits | main |
| first query on a file | joins for a search in a fresh process: the best hits of a keyword search are taken from its postings in the file before the join (as without one), and the nearest rows of a table are looked for with what its partners' conditions say of it, `c.doc_id IN (SELECT d.id … WHERE d.tenant = 5)`, `c.id IN (the hits)` (coldsets.c, jointopk.c, fts_cold.c); before, the tables were read whole once a few rounds had failed (2026-12-28) | default | 96,000 × 64 in 12,000 documents, process and all but its start: best 10 of 26,000 hits with their texts 56 → 1.4 ms, nearest 10 of a tenant's documents 95 → 2.9, nearest 10 among 13,700 hits 49 → 5.2, titles of the best hits 5.0 → 1.0 | main |
| hybrid search | a keyword search joined with the table of its texts as one query on that table: its rows are `id IN` the hits, bm25() is a value per row worked out at once from the postings, and scores go together with distances in blocks (ftshits.c, starjoin.c `searches`, colexpr.c); taken where the loops would join more hits than that costs; `snippet()` and the search's own columns are worked out for the rows shown (2026-12-28) | default | 96,000 × 64, 26,000 hits: `ORDER BY 0.7 * distance + 0.02 * bm25(f) LIMIT 10` 9.4 → 1.7 ms, `sum(-bm25(f))` per document 8.3 → 1.4, hits per language of their documents 3.3 → 0.6, with `snippet()` and the document's title 10.5 → 2.2 | main |
| columns | arithmetic on copies with reals or NULLs in loops that become SIMD (colexpr.c `operation_real`), only the blocks with listed rows, and no garbage behind NULLs (denormal numbers cost 0.6 ms of 96,000 rows) (2026-12-28) | default | three operations on 96,000 rows 0.9 → 0.3 ms | main |
| search over joins | the best chunk of each document where some rows have no vector yet: the groups of those rows are looked at by themselves (group.c `Nearest.nones`, jointopk.c `join_topk_mates`), and if each has a row with a distance the nearest rows give the first groups as without them; before, one missing vector made it a pass over all rows (2026-12-28) | default | 96,000 chunks, one without a vector: `GROUP BY doc_id ORDER BY min(distance) LIMIT 10` 2.7 → 0.22 ms, with `chunks JOIN docs` 8.9 → 0.21, `docs JOIN chunks … GROUP BY d.id` 10.9 → 0.20 | main |
| windows | the first row of each partition by column copies and distances computed in blocks (wintop.c `first_by_copies`), and windows over a join with parent tables as a query on the large table alone (window.c, starjoin.c) (2026-12-28) | default | `row_number() OVER (PARTITION BY doc_id ORDER BY distance) … rn = 1` of 96,000 chunks: 11 → 4.5 ms, with `JOIN docs … lang = 'en'` 14 → 3.5; avg() over a partition by the parent's column 16 → 5.7 | main |
| subqueries | an aggregate over a distance for each outer row, `ORDER BY (SELECT min(distance) FROM chunks WHERE doc_id = d.id)`: all groups at once also where the query vector is a constant subquery, and sooner (subgroups.c) (2026-12-28) | default | 12,000 documents 24 → 6 ms | main |
| vector index | cosine: bounds by angles instead of distances (ivf_int.h `ivf_less`, `ivf_more`): on the unit sphere |q − x| is at least the chord of the angle (q, c) less that of (c, x), which is more than |q − c| − |c − x|; for the lists' bounds and the members' annuli of the exact search, in memory and in the file, and the approximate walk leaves out lists that cannot reach the k-th distance by their mean's direction, from products it has made already (ivf_est.c `ivf_est_beyond`) (2026-12-28) | default | 96,000 × 64, a query near its rows, per search: exact top 5 38 → 25 µs, top 10 67 → 60; recall 0.95 top 1 26.6 → 12.7, top 3 31 → 18, top 10 37 → 30, recall as before; the benchmark's 100,000 and 1M × 384 (few lists read, or groups of lists) as before | main |
| filtered search | nearest rows among `x IN (SELECT …)`: the set's values are listed once for a statement, not for each row of the query around (coltree_make.c `ListedSet`); a list that finds so many rows that the vectors' lists win is not looked up at all, 16 of its values say so (ixpick.c `too_long`); rows that a list found through an index need no other test; a subquery's column is copied from the rows its index lists in one loop (scan.c `scan_column`) (2026-12-28) | default | per outer row, 96,000 chunks: `doc_id IN (SELECT id FROM docs WHERE lang = 'en')` 1.16 → 0.15 ms, `id IN (… MATCH 'a OR b')` 0.35 → 0.076, `doc_id IN (… tenant = 7)` 0.106 → 0.044; once: 1.2 → 0.6 | main |
| search over joins | a join of a large table with parents (chunks JOIN docs) as a query on the large table alone, the parents' columns as copies in its order: now also with distances in it, for the nearest rows (starjoin.c `star_near`, once the copies pay) and for each row of a query around (2026-12-27) | default | 96,000 chunks of 12,000 documents: `ORDER BY distance * f(d.created) LIMIT` 16 → 2.3 ms, avg(distance) per d.lang 16 → 4.4; 50 outer rows, nearest chunk with `d.tenant IN (…)` 31 → 9.5 ms, `d.tenant = q.user_id % 50` 20 → 4.4 | main |
| join order | what else the loops' costs know (joinown.c): how many rows a vector index would read for a distance cap, asked of the index itself with 48 of them tried (`near_search_ns`, `vindex_within_look`); all equalities that hold between two tables, not the best one; conditions that follow from others' sets; what comes before the first row, for EXISTS; and a kept plan is made again after 16 runs, when sets and indexes are there (joincost.c) (2026-12-27) | default | 600 random retrieval statements (tools/random_search.py) take 6.9 → 4.1 s, geometric mean 0.90, 73 are faster by a fifth, 16 slower by a quarter; joins under `distance < 0.1` per outer row 0.14 → 0.02 ms | main |
| filtered search | a distance cap before a long `x IN (SELECT …)`: the vector index finds its rows first, the set is asked for those (vecnear.c `scan_vec_first`); a join level keeps the query it made ready for the bounds (`ready_query`); a search by the lists stops where a scan of all codes would be through sooner, by dimensions and share (ivf_walk.c) (2026-12-27) | default | 100 × avg over `distance < 0.1 AND id IN (13,692 ids)` 8.7 → 1.9 ms | main |
| subqueries | EXISTS read as a list of values in joins too where its own scan finds few rows; equalities a join implies (a = b, b = c) are ways for it (existsin.c, joinown.c) (2026-12-27) | default | nearest documents with a tag, per row of a query table: 20 rows 73 → 1.3 ms, 135 → 6 ms; EXISTS over a join under a distance cap and a range keeping a tenth got slower, 4 → 31 ms per 100 rows | main |
| distance | distances as values: worked out for all rows, or those that WHERE's copies leave, on all cores before a sum, a group or an ORDER BY by an expression reads them, like a column's copy (colexpr.c EN_DIST; functions of them are called row by row over the block) (2026-12-27) | default | 96,000 × 64: `avg(distance)` 9.0 → 2.4 ms, per document 10 → 2.8, `ORDER BY 0.7 * d1 + 0.3 * d2 LIMIT 10` 11.9 → 3.1, `(1 - d) * exp(-age)` 11.6 → 1.7, `avg` over the rows of a filter 9.2 → 1.6 | main |
| filtered search | EXISTS (…) and scalar subqueries under a distance cap test up to 256 rows first; if these say that the row comes sooner than a look at all vectors is through, the scan stays as it is (vecnear.c `near_found_soon`) (2026-12-27) | default | 100 × `EXISTS (… pos = 0 AND distance < 0.3)` 15 → 3 ms; lists of a subquery count for the loops' order where the other conditions take a scan: 251 → 1.6 ms | main |
| filtered search | an index on the filter's column finds rows for a search only where they are few (2,048 + n/200, vecscan.c `scan_vec_wide`); else the vectors' clusters or index are walked and the filter tested on its columns' copies, also by clusters that no index asked for (before: a row at a time by the evaluator, and every index range became a list of rows) (2026-12-27) | default | top 10 among 960,000 × 64 with `day >= x` and an index on day: half of the rows 30 → 0.4 ms, nearly all 61 → 0.25, 5% 1.7 → 0.34, 1% 0.46 → 0.38, 0.1% 0.08 as before; 96,000: 2.1 → 0.12; `count(*) … distance < c` 10 → 0.25; `body LIKE '%x%'` per row of another table 1.2 → 0.33 ms | main |
| search over joins | is the join, by the tables' sizes, faster than joining the nearest rows? asked before the first round, also for min(distance) (jointopk.c `join_topk_first`; a subquery's runs remember it for up to 63 more), and after each round what it gave says how many rows the next one takes, or that there is no use (`join_topk_next`) (2026-12-27) | default | 96,000 chunks of 12,000 documents, LIMIT 5-10 or min(): within a document or a list by a key 0.9-3.4 → 0.05-0.07 ms, a tenant (1 of 50) 1.1 → 0.3; per row of another table 200 × 3.3 ms → 200 × 4 us | main |
| subqueries | `x IN (SELECT … WHERE f.q = q.id)` whose list depends only on the row of a query around: one list for the whole scan, looked up by key or index as a constant one (narrow.c `narrow_sub_fixed`), long lists kept until the next (memo.c) (2026-12-27) | default | 20 outer rows over 96,000: > 10 s → 8 ms (lists of 300), 108 → 0.8 ms, in joins 316 → 1.1 | main |
| join order | `a.k = b.k AND b.k = c.k` gives `a.k = c.k` for the planner and the loops (joinplan.c `derive_equal`), and SQLite's second way to the direct one, which counts one row less (jointerms.c `equal_twins`; found by fitting an emulator of its cost model to 10,000 of its plans) (2026-12-27) | default | joins of 3-5 tables by shared keys in SQLite's order of rows: 88.4 → 99.9%; four tables 100 → 0.06 ms | main |
| windows | ORDER BY / PARTITION BY texts of up to 4,096 different short values ranked by a dictionary (winkeys.c `by_words`, 2026-12-27) | default | 300,000 rows by (text, text): row_number 109 → 74 ms, lag 118 → 90 | main |
| vector_scan | the nearest pairs of two tables (ORDER BY their distance LIMIT k): a join level by nearness whose cap is the k-th best pair so far (vecnear.c `NearPairs`, 2026-12-27) | default | 10,000 × 10,000 vectors of 128: 5,390 → 74-84 ms | main |
| vector_scan | the int8 copy of a column with 1,024-16,383 rows after 16 searches that read all its vectors from the rows; clusters after 32 searches of one statement (correlated subqueries, windows by row of another table), also for `EXISTS (… distance < c)` within a range of rowids (vecnear.c, 2026-12-27) | default | one search among 2,000 / 10,000 / 16,000 rows of 384: 219 / 806 / 1,262 → 83 / 297 / 383 µs; the nearest of 10,000 for each of 1,000 rows 280-293 → 43-62 ms (random vectors 290 → 75), as `min(distance) … GROUP BY a.id` 1,020 → 59 (nearest.c); near duplicates by EXISTS, 10,000 rows 6,700 → 116 | main |
| access path | many lookups in one index on integers within a statement (from 1/32 of the rows on): the entries of each value by its number in an array, bounds on the second column by a binary search among its values side by side, no row read (colspans.c, 2026-12-27) | default | 200,000 × `b.user_id = a.user_id AND b.ts BETWEEN a.ts + 1 AND a.ts + 3600` 154 → 25 ms (sqlite3 36); joins by an indexed column 10-30% less | main |
| constraints | hashes of a statement's rows 16 ahead, their slots and the rows there fetched from memory meanwhile (newkeys.c, 2026-12-27) | default | 200,000 rows INSERT OR IGNORE by a text key 85 → 57 ms (sqlite3 50); INSERT OR REPLACE 110 → 9-14, mostly for the largest rowid kept instead of looked for (it was quadratic) | main |
| join | a level's other comparisons with earlier levels, `b.day BETWEEN a.day - 7 AND a.day` beside `b.cust = a.cust`, tested on the column's copy for all rows found, their other side worked out once per round; what the copy decides is not tested again and can be counted (joinbounds.c, 2026-12-27) | default | 300,000 rows with themselves, 60 per key: a week back 1490 → 155 ms (sqlite3 1000), `b.day < a.day` counted 990 → 114, 500 price ranges by region 2360 → 187 | main |
| join | hash tables of several equalities, also with expressions on their own side (`a.day = b.day + 1`), where the index of one of them finds 16 rows or more each time (hashjoin.c, `hash_several`, 2026-12-27); scalar subqueries by several keys for all rows at once (subranges.c) | default | each day with the day before, 300,000 rows: 890 → 105 ms (sqlite3 500-970), as a scalar subquery 2450 → 320 | main |
| join | rows per key estimated from pairs of any two rows, not of one row per stretch: rows of one key that lie side by side were hardly ever paired, and 60 per key taken for 3 (joinown.c, 2026-12-27) | default | (needed for the two above) | main |
| storage | `ADD COLUMN … DEFAULT` leaves the rows in the file as they are (Column.fill: the value of rows that end before the column, 2026-12-27), and makes those in memory anew in chunks, without testing what cannot fail; `DROP COLUMN` the same way | default | 400,000 rows in a file: with a DEFAULT 249 → 33 ms in a session that had read the table, 0.8 s → a few ms in a process of its own; without one 147 → 33 (sqlite3 0.4) | main |
| window | rows sorted by numbers that stand for the keys' values (integers and reals less the least one, others by their place), several keys in a word, radix sort; partitions and equal rows told by those numbers, arguments gathered from the rows once (winkeys.c, 2026-12-27) | default | 300,000 rows: ranks and running sums 95-125 → 40-55 ms, a sum over them 170 → 65-90 (sqlite3 140-600) | main |
| executor | rows of temporary tables (FROM subqueries, WITH, views) in chunks of 2 MB as those of a load, instead of a block each (scan.c `table_sink_row`, 2026-12-27) | default | 300,000 rows stored and summed 35 → 20-25 ms | main |
| join | grouped joins whose other tables have one row at most per row of the large one (by rowid or a UNIQUE text) run on the large table alone, their columns as lookups whose values computed.c keeps, per version of both tables (starjoin.c, 2026-12-27) | default | 500,000 rows: sum of REALs by region 77 → 6 ms, by category and region 121 → 12, `sum(s.qty * p.price)` 81 → 7, rows without a partner 36 → 2, DISTINCT 65 → 7, ranks over the sums 88 → 8; the first such query as long as before. The copies are made for all rows at once since 2026-12-30 (lookupfill.c: key → position → the other table's column copy, or a copy there of an expression on its row), and follow single changes: 150,000 orders by their users' city after an UPDATE of an order 23 → 1.1 ms, of a user 29 → 4, 400,000 lines by the month of their order 48 → 14 | main |
| vectors | pairs of the same kind (`b.topic = a.topic`): the rows an index finds go through the int8 copy together, also in EXISTS and count(*) of a subquery (near_level_rows, near_some); the equality is a condition of each search for the nearest rows (nearest.c ties); the copy is made once 16 times the table was read in small sets (2026-12-27) | default | 20,000 × 128 dims, 10 topics (100): pairs under a distance 2340 → 253 ms (217 → 57), the ten nearest pairs 2880 → 251 (210 → 53), the nearest of 5,000 rows by min() 1150 → 270 (119 → 41), three by a window 1630 → 280 (125 → 57), EXISTS 3030 → 660 (246 → 87) | main |
| executor | scalar subqueries that find one row by its key, `(SELECT region FROM store WHERE id = s.store_id)`, also with conditions of their own, and EXISTS, as lookups in the same way (starjoin.c mapped_sub, 2026-12-27), in grouped queries on one table and rows filtered or sorted by them; joins sorted by a column from beside the large table with LIMIT, too | default | 300,000 rows (first, later runs): sum by region 24 → 21, 1.7 ms (sqlite3 115), `WHERE (…) = 'r3'` 18 → 1.7, 0.1 (54), ORDER BY amount * (…) LIMIT 10 17 → 2.5, 1.3 (60), the join ORDER BY st.region LIMIT 10 20 → 13, 9 (46) | main |
| join | partners by a column that no key or index declares unique, as in tables loaded from a file: its values are looked at once per version of the table and kept as a hash table if they are all different (keyidx.c key_found, 2026-12-27); at most half as many rows as the large table | default | reports over tables without any key, 400,000 rows (later runs; the first as before or faster): revenue by category 73 → 11 ms, by category and month over three tables 133 → 10, by city and year 36 → 2, best sellers by a window 55 → 4 | main |
| join | the outermost table of a join filtered by the keys that the inner tables' own conditions leave (keyfilter.c, 2026-12-26): a term `key IN (…)` more for its scan, tested on the column's copy, also for keys that are expressions; the loops stay as they are, so rows and sums of REALs do | default | 500,000 rows joined with 125 of 5,000: 80 → 2.4 ms, by `'sku-' \|\| s.prod_id` 226 → 12 | main |
| join | rows per key estimated from 1,024 rows chosen by a hash and kept with the column, instead of 128 at a multiplicative step, which generated data never repeats in (joinown.c, 2026-12-26) | default | a join that went by the wrong table 103 → 3 ms | main |
| filter_scan | long lists of texts: one bit of a hash per text before the binary search (coltree.c, 2026-12-26); copies of expressions that always give a text or a number compared with a subquery's column (computed.c) | default | `sku IN (SELECT …)` with 125 texts, 500,000 rows 9 → 3.3 ms, `'sku-' \|\| id IN (SELECT …)` 70 → 3.3 | main |
| build | new rows of a WITHOUT ROWID table: their places in its order, found anyway, also tell which keys are alone, so none is hashed; rows sorted by the key are neither sorted nor searched for again, and the table is merged with them (labels.c, 2026-12-26) | default | 300,000 rows: INSERT … SELECT 146 → 70 ms, among as many others 339 → 94, UPDATE of the key of 50,000 137 → 33 | main |
| access path | what is fixed in a bound condition goes before it is planned (wherefix.c, 2026-12-26): `(5 IS NULL OR cat = 5)` is `cat = 5`, also under CASE, iif, NOT, likely and with subqueries of their own; `cat = coalesce(5, cat)` too | default | nearest 10 of 100,000 vectors with such a filter 6.9 → 0.05 ms, count and sum of 300 of 300,000 rows 5-12 → 0.05-0.1 | main |
| executor | queries that give no rows whatever FROM has: LIMIT 0 only binds, WHERE 1 = 0 (or a subquery of its own that is not true) lets subqueries, views and WITH tables of FROM be bound only (norows.c, 2026-12-26) | default | what tools ask to see a query's columns: 5-290 → 0.1 ms | main |
| subqueries | runs of correlated compounds and of queries on a correlated subquery in FROM (a window, DISTINCT, GROUP BY …) start from what the first ones bound, like those of plain ones since 25 Dec; their rows go with the run, and an IN list is written over the one before (2026-12-26) | default | 20,000 runs over 300 rows: 100-1400 → 11 MB, 0.25-0.45 of the time less | main |
| UNION ALL | a query that reads a UNION ALL (subquery, view, WITH table), alone or joined, goes into its cores (fold_union.c, 2026-12-26): totals of the parts' totals, or a UNION ALL of the query over each core with its ORDER BY and LIMIT | default | two tables of 200,000 rows: count(*) 70 → 0.1 ms, max(k) 76 → 3, `WHERE k % 100 = 5 LIMIT 10` 82 → 0.1, a join with LIMIT 87 → 0.1; the nearest 10 of two tables of 30,000 vectors 10 → 0.6 | main |
| filtered search | a keyword search joined with tables whose conditions leave few rows starts from those rows and tests the MATCH on them; the loops' order counts what a test costs, not only what it leaves (joinown.c, joinearly.c, 2026-12-26) | default | 40,000 chunks of 8,000 documents: within one document 6.2 → 0.15 ms, documents of one owner 6.4 → 0.28, a JSON field of the document 15.6 → 1.7 | main |
| filtered search | is a value in a JSON list (`'x' IN (SELECT value FROM json_each(tags))`, EXISTS) as a function, its answer kept per row of the document (jsonhas.c, 2026-12-26) | default | the same tables: keyword 42 → 2.4 ms, count 42 → 0.9, vector 9 → 1.6 | main |
| filter_scan | columns with copies of the values of expressions (computed.c, 2026-12-26): JSON fields, functions, LIKE … as columns of their own, 8 per table, made on all cores when a query is about to work them out for most rows; `stored`: without | default; stored kept | 60,000 rows × 64, a filtered search asked again: `meta ->> '$.brand' = 'b7'` 16 → 0.1 ms, `strftime('%m', day) = '12'` 8.4 → 0.15, first use 8 → 4-7; GROUP BY a JSON field 10 → 0.4, month 12 → 0.3 | main |
| filter_scan | texts by a key of 16 bytes and a hash of the rest, instead of 8 bytes (TextKey, 2026-12-26); lists over columns with NULLs, row values in lists, subqueries' values as constants; answers of filters of any shape remembered by their key (TermKey) | default | `day >= '2024-12-01'` 0.61 → 0.1 ms, `url IN (…)` 7.6 → 0.4 (100,000 rows), `seller IN (77, 78)` 0.42 → 0.05 | main |
| aggregate | DISTINCT and count(DISTINCT x) by the numbers of the values (groupkeys.c, 2026-12-26) | default | 60,000 rows: count(DISTINCT cat) 3.4 → 0.35 ms, per group 7.6 → 0.9 | main |
| build | -O3 for the files whose time goes into loops over arrays (build.sh, 2026-12-26): gcc -O2 makes SIMD code only of loops whose length it knows | default | vec1m_build 81 → 66 ms, group_by 7.9 → 7.2, r95 with a filter of 1% 3.9 → 3.4, nothing slower (9 alternating quick runs; -O3 for all files: the same) | main |
| text_index | pair_runs (explorer, 2026-12-24): the word pairs as sorted runs, one per range of rows, merged by the logarithm of the table | dropped by the explorer | phrases asked first 6.7 -> 8.9 ms per 200, keyword benchmark no better than all pairs made at the end of a load; the load 1013 -> 643 ms (main: 1552 -> 1009 ms by a better sign of a load's end, below) | exp/text_index-pair_runs at 91611df |
| vector_scan | prepared (exp/vector_scan-prepared): a bulk load also measures what CREATE VECTOR INDEX measures (the estimate's numbers, ivf_rank's slacks) | dropped (2026-12-24) | vec_index_build 41 -> 0.3 ms, but the load takes as much longer: load + index 645-697 -> 653-731 ms | exp/vector_scan-prepared at 599b8cc |
| vector_index | flat (exact scan, no index data) | kept (default before 2026-12-19) | quick vec_index_query 0.28 s (30 queries) | main |
| filter_scan | rows: WHERE evaluated on each row block | kept (default before 2026-12-19) | see above | main |
| filter_scan | `column LIKE 'text%' / '%text%'` tested block by block on the rows the column copies leave (scan_cc.c, 2026-12-23 17:55 UTC): rows and texts prefetched 24 and 10 ahead, eight bytes at a time looked at for the pattern's first character | default (ASCII patterns without `_`) | 200k rows: count with '%fix login%' 14.3-16.7 -> 5.7 ms, '%1234 ship%' 16.1 -> 2.8, 'Task 1234%' 12.0 -> 4.6 (sqlite3 12-17) | main |
| access path | joins on tables in the file (cold_join.c, 2026-12-23 17:40 UTC): a table's rows are found by its own conditions with constants, too, and the rows of the other tables count only as far as their conditions and joins let them | default for tables not in memory | one statement per process: comments of one organization's tasks 87 -> 17 ms, tasks by the name of a tag 53 -> 5, four tasks with their tags 57 -> 3 | main |
| subqueries | `(SELECT aggregate FROM … WHERE k = outer.c AND …)` for all keys at once (subgroups.c, 2026-12-23 17:20 UTC): when the runs per row have cost what one GROUP BY k over the tables does (60 ns a row, 150 in a file), that runs once and its results are looked up | default (integer, real or text keys, no group_concat) | 200k tasks with a count of 300k comments 374 -> 141 ms, 20k users: count with a partial index 58 -> 39, over a join 226 -> 134 (sqlite3 83, 11, 975) | main |
| distance | scalar_f64 (distance.c); avx2_f64 (AVX2+FMA, f64 accumulators) | kept | quick vec_exact 0.085 s (scalar, 5 queries, 20k×384); avx2_f64 0.062 s, vec_index_query 0.454 → 0.279 s | main |
| distance | avx512_f32b (avx2_f32b with 16 lanes, blocks of 64) | kept (no gain) | quick medians of 3 vs avx2_f32b: vec_exact 0.037 → 0.038 s, vec_index_query 0.193 → 0.202 s, vec_filter50 0.042 → 0.035 s (noise; per-row overhead and memory dominate) | main |
| distance | neon_f32b and the other NEON kernels (neon.c: products, int8 codes with SDOT, coding, 4 × 4 matrix product, GELU, layernorm) | default on ARM64 | since 2027-01-02 measured on a real one ("ARM64 measured" at the end); tested on x86-64 on a C model of the intrinsics (tools/arm64.sh) | main (2026-12-21) |
| embed | bert_int8 with ARMv8.6's matrix products (mat8_i8mm.c: USMMLA, 6 rows x 16 outputs, two rows' inputs laid side by side once) and attention in bf16 (neon_attention.c: BFMMLA, queries as columns, 8 at a time) | default on ARM64 where the processor has them, else SDOT and f32 (2027-01-02) | embed_docs_minilm 17.1 -> 9.6 s (8-bit products alone 11.5), a new short text 1.03 -> 0.67 ms; cosines as before (worst 0.998, 0.9996 on average) | main |
| vector_index | NEON for what ran in plain C on ARM64 (ivf_neon.c, vector.c, 2027-01-02): first codes by tables, 16 rows an instruction (and by planes), the second codes, the query's tables and planes, centroids, means and samples in 8 bits with SDOT, numbers of a vector's text | default on ARM64 | 1M x 384, blocks of 50, us a search: target 0.95 128 -> 74, 10% kept 88 -> 62, 1% kept 149 -> 82, exact 129 -> 117 | main |
| vector_index | ivf_probe: the ivf lists; below recall 1 only the nearest nprobe lists among the 6 nearest coarse groups' centroids, nprobe per target and depth (k / filter share) from a recall curve measured at build on 128 rows | kept (no gain on clustered data) | vec1m (1M x 384) r95 0.019-0.021 s vs ivf 0.021-0.024 s / 50 queries, recall 0.98; r99 falls back to exact (margin); build +0.4-0.7 s | exp/vector_index-probe (merged 2026-12-21) |
| access path | rows of a correlated subquery let go after each run (cold_release, 2026-12-23 15:55 UTC): its stand-ins are free again, so it can run any number of times from the file (until the lookups cost as much as reading the table: cold_charge); before, the 65th run read the table | default for tables not in memory | one statement per process, 100 tasks of 200k with a count, the last or no comment of 300k: 40-42 -> 3-4 ms; 2000 runs that together read all of a table: 55 -> 76 (both prices paid) | main |
| executor | first rows of compounds (compound.c, 2026-12-23): `… UNION [ALL] … ORDER BY x LIMIT k` gives each core that ORDER BY and LIMIT (after a dry run that binds them), UNION ALL without ORDER BY stops at the k-th row; first groups by an index walk under any WHERE (tried on a 32nd of the walk first); `(a, b) IN (SELECT …)` by a hash set of rows; sets hold each value once | default | 20,000 rows: feed of two tables 7.8 -> 0.06 ms, 5 groups under a WHERE 4.9 -> 0.1, `(cust, day) IN (SELECT cust, max(day) … GROUP BY cust)` 310 -> 3.3 (sqlite3 6.6), `name IN (SELECT status FROM o)` 43 -> 1.2 | main |
| executor | the cores of a compound over tables of up to 4,096 rows run with the ORDER BY as SQLite runs them (compound.c `order_cores`, 2026-12-30), where equal rows can look different: which of them comes first or stands for the others is up to each core's plan (an index walked backwards for DESC); few sorted runs one after another are joined instead of sorted by radix (keysort.c `by_runs`) | default | random compounds with equal values: 3.7% other rows than sqlite3 before, none of 210,000 since; `UNION ALL … ORDER BY ts DESC` of 2 x 4,000 rows 0.85 -> 0.95 ms (sqlite3 3.7), a UNION 0.02 (1.0) | main |
| executor | A INTERSECT B, A EXCEPT B with a LIMIT from the first 4 k + 60 different rows of both (then 16 times as many): what they give up to the smaller one of the two last rows is right (compound.c `first_cut`, 2026-12-30) | default | 150,000 orders, 20,000 users: `SELECT user_id FROM orders INTERSECT SELECT id FROM users ORDER BY 1 LIMIT 10` 5.8 -> 0.07 ms (sqlite3 0.2) | main |
| storage | small tables (up to 4,096 rows) whose rows come in the order of an index with DESC, a collation or several columns: that order is kept with the table's caches until the table changes (keyorder.c, 2026-12-30), made by radix instead of a comparison sort; where it is ORDER BY's (or GROUP BY's, DISTINCT's) a LIMIT stops the scan | default | 4,000 rows: `ORDER BY a DESC LIMIT 10` over an index on (a DESC), or by a NOCASE column with its index, 0.7-1.1 -> 0.01 ms (sqlite3 0.004), first groups by a NOCASE column 1.4 -> 0.01, of 20,000 rows 3.5 -> 0.01 | main |
| join | levels found by a range between values of the tables before (joinrange.c, 2026-12-23): a span of rowids, an index, or for two bounds without one an index sorted for it (the rows then sorted back into the table's order) | default | 1,000 rows joined with 20,000 by `o.id BETWEEN c.id AND c.id + 3` 1086 -> 0.2 ms (sqlite3 0.4), `day >= x AND day <= y` LEFT JOIN 2401 -> 0.4 ms (0.4) | main |
| executor | a join's conditions tested as soon as their tables have a row, as SQLite does (joinearly.c, 2026-12-23): before, only conditions on column copies or an index were, all others (LIKE, IN, OR, functions, subqueries, arithmetic) on finished pairs; terms with subqueries from the moment the join gives more rows than their level; a table scanned per outer row by its own terms once, as a list | default | 30,000 x 30,000 rows `a.id % 1000 = 5 AND b.id > a.id AND b.name LIKE …` 38.8 s -> 16 ms (sqlite3 3.9 s); orders of customers by name 75 -> 3.3 ms; equal joins whose terms all pass: +0-5% | main |
| executor | joins by rowid: the rows that the next outer rows will find are prefetched 6 and 3 rows ahead (joinahead.c, 2026-12-23), off when they come in order; tables of 8+ columns copy only those the query reads into the wide row; the terms still to be tested as bits | default | 300,000 orders, 200,000 customers: count 95 -> 26 ms, with a LIKE on the customer 122 -> 31 ms; 30,000 customers 43 -> 30; small inner tables equal, a join by a text column +7% | main |
| executor | views, WITH tables and FROM subqueries folded into the query that reads them (fold.c, 2026-12-23), on the syntax tree before binding; others are stored first as before | default | 1M rows: `SELECT * FROM (SELECT … FROM o) WHERE id = 500` 160 -> 0.01 ms; a vector search written over a subquery 6.4 -> 0.4 ms (30k x 64) | main |
| executor | window functions over the first k rows by the window's order, or of each partition (wintop.c), and conditions, `rn <= N` and LIMIT told to stored subqueries before they run (push.c, 2026-12-23; also to each core of a UNION ALL, whole with ORDER BY and LIMIT: 20,000 rows, one row of two tables 7.8 -> 0.02 ms, the newest 7 6.2 -> 0.03) | default | 30k x 64 `row_number() OVER (ORDER BY distance)` LIMIT 20 or rn <= 20: 14-17 -> 0.3 ms, best chunk per document 24 -> 3.3; 1M orders: top 10 numbered 620 -> 4, newest per customer 1000 -> 30 (sqlite3 1450), one customer of a GROUP BY view 20 -> 0.1 | main |
| executor | rows left open by SQL in the order of the index SQLite reads one table by: finding, ordering or covering, forwards or backwards (covering.c, joincost.c access_row_order, 2026-12-23) | default | tools/probe_index_ties.py: 79.3 -> 99.98% of the queries with sqlite3's rows in its order; small tables with an index: +0.5 us a lookup, ORDER BY another index LIMIT 5 7.9 -> 5.3 us | main |
| executor | memo: a correlated subquery's results kept by the outer columns it reads (memo.c, 2026-12-23); without it one run per outer row | default | 1M orders: customer's name by subquery 720 -> 99 ms, `amount > (SELECT avg …)` 3.0 -> 0.14 s, EXISTS over a join: out of memory -> 0.11 s | main |
| join | the last level of a join that is only counted: an index lookup's rows are taken at once (joincount.c, 2026-12-23) | default | 1M orders per customer: `c LEFT JOIN o … GROUP BY c.id` with count(o.id) 147 -> 13 ms (sqlite3 40), count(*) of the orders of 1000 customers 15 -> 1.2 ms (4.3) | main |
| row_write | values: the values encoded into the batch, a cell made of them by the tree | kept (default before 2026-12-23) | see above | main |
| statements | parallel (pipeline.c, 2026-12-22): SELECTs that wait in the input together run on several reader sessions, answers in order | kept (default before 2026-12-23) | search benchmarks x1.3-2.0 on 2 cores (vec1m_* 0.008-0.020 -> 0.004-0.013 s, hybrid 0.030 -> 0.015, group_by 0.126 -> 0.093) | exp/statements-parallel (3cd9d78) |
| statements | serial: one statement after the other | kept (default before 2026-12-22) | see above | main |
| commits | grouped (commits.c, 2026-12-22): single changes that wait in the input share a sync, their answers printed after it | kept (default before 2026-12-24) | single_inserts 0.96 -> 0.041 s; 10,000 inserts into a 100,000-row file 1.0 -> 0.05 s, 3000 random UPDATEs 0.33 -> 0.097 | main |
| commits | single: a sync for every statement outside a transaction | kept (default before 2026-12-22) | see above | main |
| vector_scan | searches over joins: the nearest 4k + 32 rows (or the best by rank) of the searched table joined first, 8 times as many while fewer than k come through, a full join past 1/8 of the table (jointopk.c, 2026-12-23); also GROUP BY … ORDER BY min(distance), and scores made of a distance (score.c: 1 - d, 1 / (1 + d), round(d, 3), -rank) in ORDER BY and WHERE | default | chunks JOIN docs, 30k x 64: 5.8 -> 0.3 ms; fts5 JOIN docs, 60k texts: 54 -> 0.3 ms (sqlite3 7.3); ORDER BY 1 - d DESC, 30k x 64: 3.3 -> 0.5 ms | main |
| vector_scan | query vectors from a scalar subquery, a one-row table, a row found by its id or the enclosing query count as constants (pinvec.c, 2026-12-23); min(distance) without GROUP BY from the nearest rows | default | 30k x 64: "more like row 7" 2.1-3.3 -> 0.5 ms (as with the vector written out); the nearest other row for 50 rows 160 -> 17 ms; first such search on a file of 100k x 128 42 -> 2 ms, the process included | main |
| vector_scan | rows without a vector (NULL, zero for cosine) kept apart in the index, the clusters and the int8 copy instead of turning them off (2026-12-23): vecscan.c puts them first or last, or leaves them out with IS NOT NULL | default | 30k x 64 with 30 such rows: nearest 5 1.3-2.5 -> 0.06 ms (as without them) | main |
| vector_scan | rows under a distance (vecnear.c): `dist < c` of WHERE left out of a top-k search by the same distance (tested on its rows afterwards); without one, the rows under c through the index or clusters (ivf_search range mode: the lists that reach that near), else the int8 bounds, else one distance loop (2026-12-22); the same as a join level (2026-12-23, `a JOIN b ON dist(a.e, b.e) < c`), which makes clusters on a table of any size at its 32nd round | default | 30k x 64: nearest 5 under 0.8 4.4 -> 0.26 ms, count under 0.8 3.1 -> 0.63 ms; near-duplicates of a table in itself (`b.id > a.id AND dist < 0.02`) 5,000 rows 1301 -> 27 ms, 30,000 rows 187 ms (every pair: 450 million distances) | main |
| aggregate | grouped before the join (joingroups.c, 2026-12-23 16:20 UTC): of the one table the aggregates read, the rows are grouped by the columns the rest of the query reads of it (one or two), a table with a row per group is joined instead, states are added (count, min, max, sums of integers) | default for joins with GROUP BY whose result does not show the order of rows, 4096+ rows, few groups, no selective condition on the other tables | 400k rows ⋈ 20k: count by the key 70 -> 18 ms, sum by a column of the other table 61 -> 10, with conditions 33 -> 17 (sqlite3 188, 150, 87); sums of reals join row by row as before. Since 2026-12-30 rows of one table with sums of their rows in the other (`p LEFT JOIN c … GROUP BY p.id`) are not joined at all: each looks its partners' states up, DISTINCT and REALs, too, and however few rows a group has: 150,000 orders with their 400,000 lines 58 -> 17 ms, a new process 114 -> 50 (sqlite3 63), only counted 43 -> 14, 110 -> 52 (44); 20,000 users with their orders 10 -> 2-4, 17-26 -> 11-14 (10-62); chains (`u LEFT JOIN orders LEFT JOIN items GROUP BY u.id`, sums of the items) 138 -> 5, 197 -> 100 (86) | main |
| aggregate | copies: count/sum/total/avg/min/max of plain columns without GROUP BY, or with GROUP BY col / col % c / col / c (one or two keys) / a text column, over an exact index or rowid slice (index slices read copies kept in the index's order), a WHERE of numeric column terms, or a whole table read the filter_scan column copies by row position (aggscan.c; integer steps inline; text copies hold 8-byte prefixes for min/max; GROUP BY: group ids first, then one loop per aggregate; a copy synced only when fresh or wanted twice without a change) | default | 2026-12-20 GROUP BY: sql_parts group_by 229.7 -> 88.6 / 179.2 -> 75.8 ms; full range 0.18 → 0.055 s (500 slice aggregates in-process 109.9 → 26.5 ms) | main |
| sort | top-k heap for ORDER BY … LIMIT (ties by arrival); stable merge sort of all rows kept for no LIMIT / DISTINCT | default | vec_exact 0.060 → 0.032 s, vec_index_query 0.255 → 0.151 s | main |
| embed | bert_f32_1thread (same, one thread); bert_f32_erff (GELU with libm erff) | kept | quick embed_docs_minilm 13.0 s; 18.4 s before blocking; erff: see the fast GELU row | main |
| join | automatic index: a join level on a statement temp table (CTE / FROM subquery result) with `col = key` gets a plain index on col (access.c auto_index_add; only when no stored value would be converted by the comparison), lookups from 16 rows | default | quick hybrid 0.724 → 0.232 s (medians of 3 vs the postings commit; the outer LEFT JOINs of 20k rows against the 50-row kw/mv CTEs were 2M ON evaluations per query); join3, group_by unchanged; 2400 random temp-table joins identical before/after | main |
| distance | cosine with the constant query's b·b computed once per statement (cos2: a·b, a·a per row) | dropped (no clear gain) | quick vec_index_query pairs 0.266/0.252/0.241 → 0.232/0.217/0.261 s; 10 queries over 20k×384 equal; results bit-identical | not committed (2026-12-18) |
| sort | top-k: ORDER BY keys computed first; a row that cannot enter the full heap is dropped before its result columns are computed or anything allocated (only when all result columns are plain columns) | dropped (no gain) | 200 exact searches over 20k×384 (2 cores Xeon @ 2.30GHz, 2026-12-19), 6 alternations: before 0.66–0.80 s, after 0.68–0.96 s; quick vec_index_query medians 0.091 → 0.097 s (noise); outputs identical. The scan is memory-bound (30 MB of f32 per query), per-row overhead is not the limit | not committed (2026-12-19) |
| embed | fast AVX2 GELU (A&S 7.1.26 erf + polynomial exp, max diff 1.2e-7 vs erff) | default | 100 texts, medians of 3: 3.24 → 2.80 s real, 6.30 → 5.39 s CPU | main |
| embed | dropped variants: polynomial exp in the softmax; matmul loop interchange; AVX-512F 4×2 kernel; AVX-512F 4×4 kernel (16 zmm accumulators, one hadd tree per 4 outputs) | dropped (no gain) | 100 texts 3.01 → 2.96 s; quick embed_docs 9.3 → 9.9 s; 9.53 → 9.45 s (noise); 4×4: quick embed_docs medians of 3 alternated 5.97 → 7.42 s (slower: AVX2 kernel already ~63% of the 2-core AVX2 FMA peak; 512-bit FMAs gain nothing here) | not committed (2026-12-18, 2026-12-19) |
| access path | range terms on rowid / indexed column (BETWEEN, <, >, …) narrow one-table scans | default | quick range 0.59 → 0.45 s | main |
| executor | constant calls cached per statement; constant text vector arguments ('[…]' without vector()) parsed once, cached on the argument | default | vec_exact 5.19 → 0.076 s (vector('…') was parsed per row); 20 exact queries over 20k×384: 19.6 → 0.12 s | c98b407, main |
| codec | vectors encoded/decoded with one memcpy on little-endian hosts (was a byte loop per float; same file format) | default | open + SELECT 1 on 20k×384: medians 28 → 23 ms; dec_value was 42% of instructions of open + 5 searches | main |
| storage | format 1: one process, whole file read at open, snapshot diff + COW apply; one fdatasync per commit with checksums in the meta page (kept in format 2) | dropped (cannot be shared) | loading 1M rows in one transaction 1.37 -> 1.10 s (2026-12-19); one sync: single_inserts 1.457 -> 1.067 s | 5a4da4f |
| storage_read | first statement `SELECT … FROM t WHERE rowid/ipk = n` on a file: one B-tree descent (store_point) instead of loading all tables | default (that shape only) | quick open_query 0.013 → 0.002 s; 300k-row file 37 → 2 ms (2026-12-19) | main |
| memory | 2 MB pages (madvise) for row chunks and arrays of 4 MB and more (bigmem.c) | default | full, medians of 9 alternating runs: vec_index_query 0.032 -> 0.029 s, vec_filter1 0.021 -> 0.019, vec_exact 0.047 -> 0.044, vec_index_insert 0.053 -> 0.050; build and loads within noise (2026-12-21, 2.10 GHz) | main |
| build | -falign-loops=32 -falign-functions=32; -O3 instead of -O2 (-march=native kept) | dropped (no gain) | quick medians of 3: vec_exact 0.037 → 0.038 s, vec_index_query 0.129 → 0.133 s; -O3: all within ±20% noise | not committed (2026-12-19) |
| vector_index | groups (in ivf_est's centroid pass): the list means multiplied only for the lists of the query's nearest coarse groups, the rest taken from their group (bound or expected distance) | dropped (2026-12-22) | expected: CPU per r95 search -5%, r99 -10%; bench hybrid 0.037 -> 0.154-0.175 s (text queries unlike the clusters); bound: searches fell back to scans | exp/vector_index-groups |
| vector_index | ivf_pq: PQ codes of the rows' offsets from their list centroid (4 bits per 2 dims, 96 B a row; 4 bits per 4 dims too coarse), scanned 32 rows at a time with per-list byte tables in registers (FAISS fast-scan, AVX-512), best R by them exact | dropped (2026-12-22) | 1M r95 CPU/search: 240 us (recall 0.975, 110 exact) vs ivf_rank 147 us (0.977, 40 exact); scan memory-bound (96 B a row); build +7 s, +96 MB | exp/vector_index-pq |
| vector_index | two cores per search: the centroid pass, the rank walk and the exact walk shared with the text models' helper thread (pool_try_run), lanes taking the next list, k-th shared | dropped (2026-12-22) | interleaved A/B, 1M: means pass 55k -> 105k cycles with the pool's 100 us spin (wake-ups), 30k with a 2 ms spin; r95 walk -10% only with 2 ms spin; exact walk -5..-12%, total equal | exp/vector_index-par |
| vector_index | exact walk: rows that pass their int8 bound fetched in a 3-stage pipeline (entry, row, vector, a survivor apart) | dropped (2026-12-22) | in-process A/B, 1M exact: exact distances 92-96k -> 61-71k cycles, walk 445-539k either way (the int8 bound pass is the cost) | exp/vector_index-pipe |
| vector_index | exact walk: a second reference point per list (the farthest member's codes) and each member's distance to it, tested before the int8 bound | dropped (2026-12-22) | 1M: 3331 -> 3322 members int8-tested a query (the k-th, ~0.55, is as far as the pivot: distances concentrate) | exp/vector_index-pivot |
| vector_index | exact search orders only the lists within its first upper bound u of the k-th distance (no filter; u = least dhi + r[k-1], from the lists nearer than the best so far), bounds squared (no roots) in 8-wide blocks, radii side by side | default (2026-12-22 10:30 UTC) | 1M exact, in-process A/B: ordering 137-169k -> 33-44k cycles a query (~45 of 2000 lists ordered), walk the same, answers identical; filtered 135k -> 105k | main (exp/vector_index-xorder) |
| filter_scan / vector_index | exact search (target 1) with a filter: the filter's `column op number` terms tested on the column copies before each member's int8 bound (only rows passing count toward giving up); the index chosen for exact searches with the copies' share as for approximate ones | default (2026-12-22) | 1M bench A/B, medians of 3: vec1m_exact_f10 0.037 -> 0.019 s, exact_f1 0.037 -> 0.014, the rest equal; vq CPU per search: f10 528 -> 181 us; identical answers (400 queries) | exp/vector_index-exactfilter |
| vector_index | exact search's centroid pass on 8-bit centroids (VNNI) with rigorous bounds (|q - q~||c| + |q~||c - c~|), bf16 kept for the rest | default (2026-12-22) | interleaved A/B (one process, alternating per search, 1M): the pass 139k -> 71k cycles, lists read 6.12 -> 6.29; identical answers | exp/vector_index-cent8 |
| embed | first embed() of a process (2026-12-21 21:25 UTC): weights' pages mapped a layer at a time (MADV_POPULATE_READ), the pass for each row's largest weight 4 sums wide with prefetching, the vocabulary read without a JSON node per word, word pieces hashed in one pass | default | open_embed (bench, middle of 5 starts) medians 18 → 14 ms; a process with one embed() best 11.3 → 8.5 ms; tokenizer.json 5 → 1.9 ms | main |
| embed | batch: the embed() texts of one INSERT/UPDATE prefetched, one text per thread (main + helper), no product split | default (2+ texts) | quick embed_docs_minilm medians of 3: 7.15 → 6.60 s; 100 texts: 3.47 → 2.77 s | main |
| embed | weights: F32 tensors used in place from the mmap'd model.safetensors; a batch (2+ texts of one INSERT) copies them out first (MINIDB_EMBED_COPY=1: always copy); first use (2026-12-20): tokenizer loaded on its own thread while the weights load, AMX tiles packed by 16×16 register transposes (no scatters, no clearing), static model rows in place from the mapping (MADV_POPULATE_READ) | default | quick open_embed 0.085/0.070 → 0.029/0.033 s; embed_docs_minilm with weights left mapped was slower in the bench (5.5/6.0 → 7.1/6.8 s), with the copy before batches 5.5/5.8 vs 6.2/5.4 s (noise); first-use 2026-12-20: fresh-process embed() minilm 17.2 -> 15.5 ms, potion 22.6 -> 8.7 ms | main |
| filter_scan | columns made with a bulk load of vectors (colcache_loaded, 2026-12-21 22:20 UTC): the number columns of a table with vectors are copied in one pass on all cores right after the load, not by the first filtered search | default | 1M bench data, first 50 searches at recall 0.95 (later ones): f10 30–35 → 11.6 ms (11), f1 41–67 → 10.5 (10), f01 44–59 → 16.1 (15.5); load of 1M rows 8.0 s either way | main |
| filter_scan | the last answers of a column-copy filter kept (colcache.c Memo, 2026-12-21 22:40 UTC): the same WHERE again at the same table version (another query vector) copies the rows instead of a pass over the column | default | 1M bench data, 50 searches `WHERE sub = 7` (0.1%): r95 16 → 7–8 ms, r99 15 → 6, exact 11 → 5.5; now half the time of no filter (SPEC: at least as fast) | main |
| window | rows sorted for a window whose 1-2 PARTITION BY / ORDER BY keys are all integers: fixed-size records (keys mapped to unsigned, DESC inverted, ties by the previous order) instead of compare_keys on Values (02:57 UTC) | default | 50k rows `sum(b) OVER (PARTITION BY d)`: 22 → 10 ms (SQLite 6-11) | main |
| functions | LIKE with an ASCII pattern whose `%` are only at its ends (`abc%`, `%abc`, `%abc%`, `abc`) and no `_` or ESCAPE: compared byte by byte with ASCII letters folded; texts with other characters still go to the general matcher where they would be searched (02:23 UTC) | default | 300k rows, `c LIKE 'name42%'`: 17 → 12 ms (SQLite 12-15) | main |
| joins | a small inner table (4-15 rows) is looked up by rowid or index like a large one instead of scanned per outer row; as the outer loop it is still scanned (its row order) (02:20 UTC) | default | 300k x 13-row join on the rowid with GROUP BY: 110 → 34-53 ms (SQLite 64-114) | main |
| subqueries | correlated EXISTS whose only outer reference is `inner = outer column`: from the second outer row on, the inner values of the rows passing the rest of WHERE are found once (a query of their own) and kept in a hash set with the comparison's affinity and collation; each row is a probe (select.c exists_by_set) (02:14 UTC) | default | 1M outer rows, 5 inner: 600 → 47 ms (SQLite 50 ms with its bloom filter) | main |
| load | read_vectors() maps its file: the rows' vectors point into the mapping instead of being copied (Table.mapped, unmapped with the table) (2026-12-22 02:00 UTC) | default | 1M x 384 INSERT … SELECT FROM read_vectors: 4.5 → 3.8 s, anonymous memory peak 3.1 → 2.9-3.0 GB (the peak is the caches made after the load, not the copy) | main |
| access path | `col IN (SELECT …)` on an indexed column or the rowid: the subquery (not a correlated one: a dry run binds it first) runs once, its values converted as the comparison would, and become lookups like an IN list (narrow.c in_list; also for tables in the file); not when the comparison would convert the column, or for more values than rows/8 (2026-12-22 01:50 UTC; cap rows/32 → rows/8 at 02:20) | default | 1M rows, 5 values: 66 ms → 36 us in memory; fresh process on 200k rows 26-31 → 2.9 ms; 300k rows, 30k values 23 → 8.3 ms (SQLite 7.5) | main |
| hybrid / semi-join | the semi-join list of `a.k IS NOT NULL OR b.k IS NOT NULL` over LEFT JOINs: when the first table's key column holds ascending integers (ids, checked once per table version: `colcache_view_sorted`) and the keys are few, a binary search per key instead of a pass over the column copy (2026-12-22 01:20 UTC) | default | hybrid bench (full, 30 queries) 0.043-0.062 → 0.034-0.036 s; 200k docs: 1.7 → 1.2 ms per query | main |
| caches after writes | appends keep caches (Table.grow_from, `table_grown_since`: column copies, vcache and ivf skip the rows they had); column copies close the gaps of a DELETE (`cc_close_gaps`); blocks re-read only when a Row changed; ivf keeps its centroids' tiles for placing rows (made once; without AMX a few rows try every centroid) (2026-12-22 00:45-01:00 UTC) | default | 200k x 384, an INSERT then a search: 0.57 → 0.37 ms, with `WHERE cat = 7` 1.43 → 0.58 ms; a DELETE then the filtered search 2.86 → 0.96 ms; 1M: filtered DELETE then search 23.8 → 3.4 ms, INSERT then search 8.5 → 1.1 ms; kept tiles: 1480 INSERT+search pairs (200k) 0.51 → 0.45 s; closing gaps marks every block it compared fresh: 1480 DELETE + filtered search pairs 2.05 → 1.70 s. Tried and dropped: after a DELETE, the first search finding its members' positions by binary search over the dead slots instead of making the position map (13.7% of the time in dead_before vs 5% for the map) | main |
| access | column index kept through DELETE (colidx_deleted, 2026-12-22 00:20 UTC): the deleted rows are noted as pending positions (up to 1024 + n/256); the next lookup makes new arrays without them (one O(n) pass) | default | 1M rows, a DELETE then `WHERE k = ?`: 14.8 ms (scan) → 3.1 ms; the DELETE itself 1.3-1.5 ms | main |
| access | column indexes shared by clones (colidx_clone, 2026-12-21 23:55 UTC): a table's clone (each write transaction, each server write) takes the positions of its built indexes (refcounted); with threads running, a rebuild makes a new node instead of changing one others read | default | server, 300k rows: lookup after an INSERT 2.1 ms → 63 us; CLI transaction then lookup 1M rows 7 ms → 40 us; server_commit_8 unchanged | main |
| access | column index kept through appends (colindex.c with_tail, 2026-12-21 23:05 UTC): rows appended since the index was built (up to 1024 + n/1024) are tested one by one after the binary search, their matches last; more appended: built again at once | default | 1M rows, an INSERT then `WHERE k = ?`: 4.6 ms (scan) → 40 us; the INSERT 550 → 170 us | main |
| text_index | one-word ranking by a pass over the rows (fts_rank_one_word, 2026-12-21): a count byte per row, for every count the longest row that can still be among the first k; 16-64 rows at a time (AVX-512, AVX2, NEON) | default for one word, prefix, NOT with 1,000+ postings | full keyword (200k docs, 200 q) 0.035 → 0.016 s (best of 6); NOT 366 → 94 µs, prefix 249 → 79 µs; AVX2 as fast as AVX-512; the plain loop no faster than before | main |
| text_index | made from the stored index (fts_index_offer, fts_build_from, 2026-12-21 23:00 UTC) when a table is read into memory unchanged since it was stored; its words read at once and decoded on several threads (2026-12-24); word pairs found when a phrase asks for one, all of them (fts_pairs.c: two bucket sorts into flat arrays) once that has cost half as much, or when many rows have been loaded and no other statement waits (fts_pairs_loaded; before, for two hours, the searches after a load paid for them: full keyword benchmark 0.036 instead of 0.015 s, hybrid 0.057 instead of 0.013); weights of bm25() from the postings (weighted_topk: a bound with the largest weight, columns looked into for the rows left: 4% of them); ORDER BY rank LIMIT k with further conditions tests the best rows first (jointopk.c), count(*) from exact postings, a join level by a MATCH with another table's text (access.c LP_MATCH) | default | 200k documents, first MATCH after the table was read: 410–460 → 203–218 ms; a build by tokenizing 434–464 → 308–333 ms; 2026-12-24: a process with 55 searches in a file 252 → 121 ms, 200 different phrases 272 → 228, 200k documents loaded and searched 556 → 344 ms; the shapes of tools/probe_fts_shapes.py on 10k documents, 200 queries: 2.8–4.1 → 0.4 s (sqlite3 2.6) | main |
| text_index | forward index: MATCH/bm25 test candidate rows from term ids instead of tokenizing them (twice) | default (with postings) | full keyword (200k docs, 200 q) 2.17 → 0.85 s (medians of 3, 2026-12-19, 2.30 GHz) | main |
| text_index | top-k: `MATCH const ORDER BY rank LIMIT k` scores candidates in one loop (fts_match_topk), executor sees only rows that can reach the first k; bag-of-terms queries (single words, prefixes, AND/OR/NOT, no column filter/NEAR/^): candidates are exact (NOT subtracts the right side's rows) and bm25 comes from per-row counts kept in the postings, no row tokens read; pair postings for phrases (21:20) | default | 21:30: pair postings + prefix bitmap + one-term scoring: full keyword 0.103 → 0.032 s (phrase 1.27 ms → 50 µs); full keyword 0.85 → 0.31 s (SQLite in-process 1.12 s); bag scoring (2026-12-19): 0.22/0.25 → 0.13/0.14 s; per kind (99 q): term 244 → 73 µs, OR 555 → 155, NOT 2.6 → 0.59 ms, prefix 1.8 → 0.98 → 0.55 ms (a prefix's IDF row count = its candidates, no row pass), phrase unchanged 1.3 ms (a one-pass phrase-bag scorer was slower: dropped) | main |
| join | semi-join filter on level 0 for `WHERE a.x IS NOT NULL OR b.y IS NOT NULL` over `colk = col0` levels (hash sets of numeric keys, access.c) | default | full hybrid 4.19 → 2.75 s; outer join 200k × two 50-row CTEs 48 → 9.5 ms/query | main |

## vector_index: ivf_probe (exploration 2026-12-20 23:45 - 2026-12-21, exp/vector_index-probe)
Idea: stage 11 recall targets by searching less of the ivf index: lists
in order of centroid distance, stop after nprobe(target) lists; nprobe
from a recall curve measured at build (128 table rows as queries, their
exact neighbours at depths 10/100/1000, share found within the first p
lists; target + 0.015 margin); a filter deepens the depth to k / share.
Later: only the centroids of the 6 nearest coarse groups are scored
(and calibrated on the same candidates), a filter that keeps fewer
than k rows there falls back to the exact scan.
Results (2026-12-21, 2 cores Xeon 2.3 GHz, AVX-512/AMX, vec1m full,
50 queries): ivf exact r95 0.021-0.024 s; ivf_probe r95 0.019-0.021 s,
recall 0.98 (target 0.95), r90 recall 0.946; with 4000 lists instead of
2000: slower (0.027 s) and build 3.5 s. Random (unclustered) 100k x 384:
both fall back to the scan (no list structure to exploit).
Why no gain: on the bench's clustered data the exact walk already
tests only ~3300 rows (6 of 2000 lists, triangle bounds on members'
distances to their centroid); nprobe 4 lists test as many. Per query:
~12 us parse, ~130 us scoring 2000 centroids (bf16), ~365 us member
int8 bounds (~110 ns each) + exact re-rank; the approximate method
saves part of the centroid pass only.
Found on the way (merged to main): the int8 copy must exist before the
ivf build so lists get their code copies (after reopening: walk 1288 ->
365 us); filtered top-k through the index from 5% kept rows (10%
filter 0.121 -> 0.043 s); 16-bit column copies (0.1% filter 0.035 ->
0.011 s); parallel first fill of a column copy (41 -> 25 ms).
Tried and dropped: building every numeric column's copy in one pass on
the first filter (r95_f1 0.056 -> 0.095 s: the pass costs about the
sum of the columns); 4000 lists for ivf_probe.
Decision: keep ivf_probe as a switchable method (correct, as fast);
ivf stays the default. Next levers: member bounds from 4-bit list copies
(half the bytes), fewer centroids scored in exact mode via coarse-group
bounds (d(q, group) - group radius), persisting the ivf and codes.

## vector_index: cheaper exact walk (exploration 2026-12-21 00:10 UTC, exp/vector_index-walk4)
Idea: the exact ivf query (1M x 384 clustered, ~0.45 ms) spends ~80-130
us scoring 2000 centroids, ~200 us on ~3300 members' int8 bounds (list
copies) and ~65 us on ~180 survivors' exact distances (instrumented).
Tried (tools/vec_recall.py, 1M file, 50 queries, alternated):
(a) bound whole coarse groups (distance to the group center minus the
largest centroid distance + list radius) before scoring their
centroids: every query opened all 44 groups (in 384 dims the bounds
never prune) -> dropped; (b) a 4-bit bound per member before the int8
one (4-bit list copies): 0.461 -> 0.665 ms (the members of the probed
lists are all near the query, 4-bit bounds rarely exclude them) ->
dropped; (c) int8 bounds 16 members at a time (one transposed
reduction): 0.462/0.472 vs 0.500/0.449 ms, no change (the walk is bound
by reading ~1.3 MB of codes per query, not by arithmetic) -> dropped.
Kept from the branch: coarse groups are now built with AMX tiles too
(ivf_probe's approximate mode scores only the nearest groups' centroids;
default build time unchanged, 1.34 s).
Next: per-query parallelism (two cores split the lists: a memory-bound
walk scales), fewer bytes per member that still bound tightly
(residual codes against the list centroid: smaller error than codes of
the raw vector), persisting the ivf and codes in the file.

## vector_index: ivf_est (exploration 2026-12-21, exp/vector_index-est)
Idea: the exact walk needs distance bounds, which say nothing for a query
far from every cluster: hybrid's real-text queries over the synthetic
vectors, and most queries over real text embeddings, end in a scan of all
rows. Statistics say more than bounds: a row x of list L (centroid c,
mean squared distance to it r²) has q·x = q·c + q·(x−c), and over the
rows of L the second part is spread around 0 with variance r²·v(q). So a
list of n rows holds n·S((T − q·c)/(r·√v)) rows better than the k-th best
T found so far, S = the upper tail of the normalized spread. Lists are
read in order of q·c + 2.5·r·√v; the search stops when the sum of that
over the unread lists is below (1 − target)·k / 2.
- v(q): from the scores of a fixed sample of rows of all lists (their own
  centroid's score subtracted), so no covariance matrix is needed.
- S: measured at build from 128 rows as queries against 8192 sampled rows
  (real embeddings have a heavier tail than the normal distribution: 10
  times at 3 sd, 100 times at 4).
- Per query, S is multiplied by (rows found better than T + 5) / (rows
  expected in the lists read + 5).
Simulation (numpy, 2026-12-21; share of the rows read, recall):
| data, queries | k | target 0.95 | target 0.99 |
|---|---|---|---|
| 200k synthetic clusters, hybrid's 30 text queries | 50 | 2.1%, 0.989 | 3.6%, 0.997 |
| the same, queries from the clusters | 10 | 0.34%, 1.000 | 0.34%, 1.000 |
| 76k passages of the reference docs (minilm), 30 questions | 10 | 11%, 0.967 | - |
| the same | 50 | 14%, 0.961 | - |
| the same, other passages as queries | 10 | 25%, 0.991 | - |
Found while building it:
- The tail S must be counted apart by how near the query is to the list
  (|q − c|² / r²): k-means on a small sample makes small lists around
  single rows next to a cluster's large one, whose rows are not where rho·c
  says; only near queries see them. One tail for all made far queries read
  47% of the rows instead of 1.6%.
- Short codes: signs of x − c with three numbers per row estimate the
  distance without bias (RaBitQ, without its random rotation); 2 more bits
  per dimension leave little for exact distances. The signs alone let 68%
  of a query's own cluster pass at 3 sd, the 3 bits about 1%.
- The errors were exactly as calculated on synthetic data and on real
  embeddings, except: dimensions that are always about 0 (minilm has two)
  gave sign and size bits that did not agree; a table in one tight ball
  far from 0 has errors 18% larger. They are now measured at the build.
- Software prefetching 20 lines ahead halved the time of the scans over
  short codes (88 -> 44 µs for 3300 rows), 48 lines ahead took 77 -> 60 µs
  for the pass over 2000 centroids: this machine's own prefetching is weak
  for short runs. Worth trying in the other scans.
- Build: lists sorted and their codes copied in one parallel pass into
  shared blocks (ivf_lists.c), 50 -> 24 ms for 200k rows.
Results (2026-12-21, 2 cores Xeon 2.10 GHz, AVX-512/AMX): the table above.
Per query on 1M x 384 (near queries): centroids 60 µs, spread and order
27, scan of 3350 signs 44, 3-bit codes and 34 exact distances 95, all else
of the statement 85.
Calibration (2026-12-21 16:00 UTC; tools/probe_recall.py on many kinds of
data had some groups of queries far below their target):
- Queries were among the rows the tail is counted with (4096 and 256 rows
  at even steps meet): 1/4096 of them seemed to be at any distance.
- The centroid is the mean of ~16 sample rows of its list, or stale after
  inserts: the lists' own means (32 rows, pulled towards the centroid as
  James and Stein do; updated with every insert) made the estimates exact
  on synthetic clusters (the tail is then the normal one to 3 digits).
- Everything (codes, means, 8-bit products) is now relative to the mean of
  all centroids: a table in one tight ball had recall 0.5, now the target.
- Tails without enough pairs at the build take the nearer class's or the
  normal one; rows of tiny lists do not count.
- Queries made from one row (half way between two rows; a noisy copy) in
  data without clusters: the row is found by its list's place among the
  others, not by any tail; counted at the build ("kin").
- Margin 6 instead of 4. Result: 1 of 720 groups below target (0.967 for
  0.99) instead of 16 of 540; real questions at 0.95: 0.91 -> 0.937 (30
  questions, k 10), k 50 0.941 -> 0.957; time per query about the same
  (fewer lists for near queries, more for far ones).
Filters (2026-12-21 14:00 UTC): the WHERE's `column op number` terms are
tested on the column copies inside the walk, first when they keep under
25%, else after the 1-bit scan. 1M rows, ms per query: 10% kept 0.45 ->
0.21, 1% 2.27 -> 0.21 (was filter first), 0.1% stays with filter first.
The copies are made once an eighth of the column's rows have been tested
one by one (making them for one query costs more than it saves).

Tried in the simulation and left out: the spread per list from its own
low-rank covariance (4 directions: 15% fewer rows, 5 times the centroid
work); its exact value halves the rows read, so a cheap way to get it
would be worth it.

## vector_scan: clusters (exploration 2026-12-21, exp/vector_scan-clusters)
Idea: an exact top-k search without an index read the 4-bit copy of every
row: 2.7 ms for 200,000 x 384, 16 ms for 1M, bound by memory. An exact walk
over an ivf index reads a few lists: 0.3 and 0.5 ms. So the lists are made
for every large table of vectors while it is loaded, as the int8 copy was
before; nobody has to know about indexes to get fast exact answers.
Approaches weighed: (a) clusters made at the first search: it would take
0.3 to 2.5 s; (b) after some searches, when scanning has cost as much as
making them: 100 searches too late; (c) in a thread of its own, or when no
statement comes: slows down what runs beside it on two cores, and often is
not ready in time; (d) while loading, before the INSERT answers: chosen;
not when the INSERT is the last statement of a script.
Results (2026-12-21, 2 cores Xeon 2.10 GHz, AMX), full benchmarks:
| | sq8 | clusters |
|---|---|---|
| vec_exact (10 queries, 200k) | 0.027 s | 0.003 |
| vec1m_scan (50 queries, 1M) | 0.80 | 0.033 |
| vec_index_build | 0.33 | 0.019 (takes the lists over) |
| vec1m_build | 2.5 | 0.043 |
| INSERT of 200k / 1M rows from read_vectors | 1.26 / 5.6 s | 1.40 / 7.5 |
So the work of building an index has moved into the load; the sum of
both is a little less than before.
Found on the way:
- Made inside the INSERT, the lists were slow for the first queries (4
  times): the statement's own copies of the rows had used up the memory
  limit, so the lists lay in the temporary file. Now the arena and the
  temporary tables are freed first (vectors_loaded at the end of execute).
- Rows of large INSERTs and read_vectors() in 2 MB chunks (RowBulk):
  INSERT of 1M rows 7.9 -> 6.9 s, searches 0.31 -> 0.18 ms (fewer TLB
  misses in the exact distances).
- New members merged into a list in one go: placing 7000 rows 2x faster.
- Lists are made anew when the table is four times as large (also those of
  an index); rows are placed when an eighth waits, or when no statement
  comes for 0.1 s (vectors_idle).
Weak spots: only cosine; +0.6 KB of memory per row of 384 dimensions (as
an index); not stored in the file without an index.
Decision: default. sq8 and f32 stay.

## vector search in a file that was not read (2026-12-21 20:00 UTC)
One process per query (`minidb db < query`): searches through the index in
the file were exact, so a near query fetched the rows of 5 whole lists by
rowid, a far one read the whole table. Now method ivf_est stores its
statistics and the short codes too (192 bytes per row of 384 dimensions,
+10% of the file), and the search in the file goes like the one in memory
(ivf_file_est_search): rows are only fetched for exact distances, the most
promising first. Milliseconds per query with starting the program:
| data | filter | before | now |
|---|---|---|---|
| 1M x 384 clusters, near queries | none | 27 | 4.3 |
| | 10% / 1% / 0.1% kept | 30 / 30 / 557 | 7.5 / 19 / 144 |
| 76k text passages, questions | none | 55 | 3.1 |
| | 10% / 1% / 0.1% | 30 / 24 / 24 | 4.2 / 16 / 31 |
In one process the table now stays unread for hundreds of searches (0.3 ms
each, in memory 0.2). Storing 200 MB of codes for 1M rows takes 0.3 s; it
is done when no input comes for 0.1 s.
Not done: reading codes and statistics back when the table is read into
memory (they are made again then).

## vector_index: exact searches in the file by what the codes say for certain (2026-12-29)
Scores (`1 - distance`), ranges, groups and windows must be exact, and in a
fresh process that went by the lists' radii alone: on 200,000 x 256 whose
clusters overlap all 513 lists may hold one of the 10 nearest, so the table
was read whole (180-250 ms). The 3-bit codes stored for the approximate search
bound a distance for certain, too (ivf_sure.h): the angle between a row's
difference to its centroid and its code's vector is stored, about 11 degrees,
so e·w is known up to +- 0.2 |e||w| (by the signs alone, 37 degrees, +- 0.6),
where the radius leaves +- |e||w|. The query is rounded to 8 bits a dimension
and that error added. ivf_file_sure.c gathers the rows whose lower bound is
below the k-th smallest upper bound, looks them up in the order of the
estimates, and stops when no lower bound is left below the k-th distance;
with a filter it starts from 4 k + 16 bounds and goes round again with the
share that passed. Ranges count the rows by the codes first and give up before
any is read when they are more than a tenth of the table.
| 200,000 x 256, fresh process, ms | before | now |
|---|---|---|
| best 5 / 50 by `1 - distance` | 185-220 | 6-8 |
| `count(*) WHERE distance < 0.3` | 65 | 8 |
| best documents by `min(distance)` | 200 | 6 |
| 60,000 x 64: the same | 14 / 9 / 15 | 1.5 / 1.6 / 1.5 |
640 rows are looked up where 13 are wanted: as many as the query's own cluster
has, whose rows are all about as near. On 1M x 384 in tight clusters it is the
18 ms of before: 3,000 rows of the query's cluster lie within the bounds'
width, and each costs 6 us (two page faults); finer codes would do, for 20%
more file. The approximate search reads the second codes only of the rows that
the first ones leave now: 6.7 -> 4 ms there.
What it uncovered: two paths of the days before (mixcap.c, nearcap.c) took the
rows of an approximate search in the file for all nearest ones.

## vector_scan: a table in the file without an index (2026-12-29)
The first search of a process on a table without a vector index went through the
executor row by row (65 ms for 200,000 x 256), or, for scores, joins and groups,
read the table into memory first (140-250 ms). Now (filenear.c) every thread
takes a part of the table's pages, computes the distances where the vectors lie
and keeps the nearest 4,096 or 8 k rows (ties too); the rows wanted are looked up
afterwards, and the list stays for the next round of a join's search and for the
same vector asked again. A filter is tested on 128 rows first: only where one of
some hundred passes is it done this way. A third of the pass is charged to the
table, so the third such search reads it into memory (125 ms, later ones 1 ms).
200,000 x 256, 2 cores: `ORDER BY distance LIMIT 5` 65 -> 33 ms, `1 - distance`
139-241 -> 35, joined with its documents 168-236 -> 36, `WHERE distance < 0.8`
(more than an index search is good for) 64 -> 34; two searches in one process
195 -> 70.

## topk: scores with a keyword rank in them, and with wide other terms (2026-12-29)
`0.7 * (1 - distance) - 0.3 * bm25(f)` over a frequent word: mixcap.c bounds the
distance of the first rows by the range of the other terms; that of a rank is
known, too: 0 at the most, and at least the best row's (which the postings give
in 1-4 ms). It pays from 12 M numbers in the found rows' vectors on (65,000 x
384), or, in a fresh process, when more than a quarter of the table is found
(else its rows are looked up as soon); a count of the hits decides (0.1 ms).
200,000 x 384, words in 168,000 / 65,000 / 27,000 / 11,000 rows, in memory:
23 / 10 / 5.4 / 6.9 -> 1.4 / 1.6 / 4.2 / 5.2 ms; fresh: 330 / 140 -> 60 / 110.
Where the other terms tell more than the distance (`+ 0.5 * boost`) no bound
helps; colbounds.c takes the distances' bounds from the int8 copies, computes
the score's expression with the lower and with the upper one (each row's score
is a + b * distance, so it lies between), and leaves the rows that can reach the
k-th best to the scan: 200,000 x 256, 16-17 -> 8-9 ms. Expressions of a few
listed rows are worked out for these alone (view_of_some).
Rows of a keyword search in the file whose values nobody asks for lie in one
block of large pages now, their slot behind them, instead of each in a chunk
with an entry in a hash table: 168,000 hits counted 10-15 -> 4.2 ms, joined for
the nearest ones 35 -> 18.

## topk: groups whose key WHERE fixes, vectors from subqueries, groups by a rank (2026-12-29)
Found by probe_search_mix.py --worst on 200,000 x 256 (in memory / a fresh
process, ms): `min(distance) … WHERE d.lang = 'en' GROUP BY d.lang` 38 / 410 ->
8 / 15, the best three of one language by `row_number()` 103 / 310 -> 10 / 45, of
one position 3 / 90 -> 3 / 8: a group whose key is given needs as many rows as are
asked for and no count of the others (groupcap.c one_group_cap; before, the
search wanted 50 groups and went on over the whole table). Query vectors from a
subquery are pinned before the ways that look for a constant are asked
(select_rows), in HAVING, too. Conditions on the chunks themselves (`c.id <> 77`)
hinder the search for few groups in the file only where fewer than 3 of 10 rows
pass (128 of them are looked at): 140 -> 10. Groups of a column of the large table
with an index on it: its values come from that index, 66-118 -> 15.
Documents by their best chunk's rank with other aggregates (`min(rank),
count(*)`, d.title): the way of the distances (groupbest.c by_keys), 200,000
texts, two words in 138,000: 8-9 -> 2.5, fresh 130 -> 14-16; the join in the file
looks rows up by the keys of the source with the fewest rows.

## text_index: postings kept up to date (2026-12-21 17:00 UTC)
A keyword search after one UPDATE or DELETE in 200,000 documents took 550
ms: the posting index was made again. Rows now have slots (their numbers
when the index was made, gaps where rows were deleted), so that a changed
row only touches the lists of its own terms and word pairs. Finding what
changed compares the row pointers (0.15 ms for 200,000). Search after an
UPDATE or DELETE 550 -> 0.65 ms, alone 0.25 as before; loading the same.
The index is packed when a sixteenth of its slots are gaps.

## caches kept up to date by slots (2026-12-21 18:00 UTC)
A vector search after one changed row in 200,000 x 384 took 9 to 12 ms, after
a DELETE 160 ms: the inverted file renumbered all entries, the int8 copy
coded every row behind the deleted one again. Now rowslots.c compares the
row pointers (0.15 ms) and says which rows are gone, changed and new; the
inverted file (ivf_sync.c) and the keyword index number rows by slots that
stay when others are deleted. An approximate search no longer brings the
int8 copy up to date, which it does not use.
| search after one | before | now | now, recall 1 | now, no index |
|---|---|---|---|---|
| INSERT | 9.7 ms | 0.80 | 3.0 | 5.9 |
| UPDATE | 8.9 | 0.84 | 2.2 | 5.7 |
| DELETE | 162 | 0.64 | 13.7 | 18.7 |
(alone 0.47, 0.37, 2.6 ms.) Left: the int8 copy moves its rows down by
memmove, positions instead of slots because scans read it in order.

## Ideas
- vectors, ARM64: **vector literals by their commas** (2027-01-02): a prototype in NEON
  that finds the commas 64 bytes at a time and turns the 16 bytes that end at each into a number took 30 cycles a
  number, `plain_number` about 45 (384 numbers: about 1.5 us of a search; measured while other programs ran, so
  measure again). It is what exp/vector_parse-blocks does with AVX-512: build it as the ARM64 side of that area once
  that proposal is decided.
- search: **the hybrid query's join** (2027-01-02, looked at only): of 313-350 us a query the keyword search takes about
  40, the vector side (k = 50, far queries) 188, the join of the two about 100.
- executor: **window functions as columns** (2026-12-27): keys are numbers now
  (winkeys.c: 130-180 ns a row, was 300-400), half of the rest is the rows of the
  result. `SELECT sum(d) FROM (SELECT x - lag(x) OVER (…) AS d FROM t)` could
  run on t itself, with the window's values as one more column by position (as
  EX_LOOKUP is one by key), kept until t changes: 20-50 ns a row the first
  time, 5 afterwards. The rows have to be visited in the window's order where
  sums of REALs or rows without ORDER BY show it.
- vectors: **clusters by the L2 distance**: nearest pairs and searches per row by
  vec_distance_l2 go by the int8 copy alone (10,000 × 10,000: 1,230 ms, cosine 74).
- storage: **ALTER TABLE ADD COLUMN without touching the rows in memory** (2026-12-27):
  400,000 rows 33 ms, sqlite3 0.4: every row is made anew with room for one more value.
  Rows with fewer values than the table has columns would need every reader of
  `vals[c]` to know; or the new column's values come with the first change.
- executor: **a WITH table, or a subquery in FROM, as the partner** of a star
  join (2026-12-27): grouped ones have a key by their making; 45-60 ms at 300,000 rows
  (sqlite3 110-430), the copies would be made for each statement.
- storage: **where every 16th cell of a leaf begins** (2026-12-25): cells of a
  leaf are found one after the other (0.3-0.7 us a row of the ~2 us that a row
  costs when an index names it in a table still in the file; sqlite3 ~0.3 us).
  Their offsets could stand in the bytes a full leaf leaves free, with a flag
  that older pages do not have: old files stay readable, old programs ignore them.
- search: **what a search reads every time** (from exp/statements-batched,
  2026-12-23): in a bench block a search takes 160-200 us against 95-137 in
  the engine alone, as the client shares the caches; the largest part that
  every query read was the lists' means (768 KB at 1M rows; the groups of
  lists of 2026-12-23 leave ~230 KB since the sample is relative to its lists' means,
  2026-12-24). The 1-bit scan (25
  cycles a row) could read 4-bit groups of signs through pshufb tables of
  the query's partial sums, 64 rows at once. Keyword searches side by side
  wait for each other now and then: which lock is not known.
- storage: **the COMMIT of a load, continued** (from exp/row_write-cells,
  2026-12-23; 0.19 of load_rows' 0.43 s): rows encoded on several threads
  (pieces of the sorted change log from a shared counter, each thread's
  cells in buffers of its own, strung together in order; about 30 ms of the
  load on 2 cores, 50 on 8), and pages packed right into the pager's buffer
  (pack_leaves' copy of every page is copied again by pager_write).
- storage: **rows without gaps to close** (2026-12-22 18:00 UTC): deleting a
  row, or inserting one in the middle, moves the pointers of the rows
  before or after it, whichever are fewer (since 2026-12-23 18:50 UTC; the
  oldest or newest row costs nothing, one in the middle of 1M 0.2-0.4 ms),
  and the copies of columns 20 bytes a row in the same way. Blocks of some
  hundred entries with a small table of their first positions would make
  every delete a few microseconds; every reader of Table.rows and of the
  copies by position is touched.
- embed: **the encoder sideways** (2026-12-22 15:55 UTC, from the phase
  times below): TDPBSSD of W's rows with X in the interleaved layout gives
  dims x tokens instead of tokens x dims. Queries as columns and values as
  rows of dims are what attention wants anyway, layernorm and GELU work on
  16 tokens at once (no adding up across a register), and the next
  product's input is 4 dims interleaved: no transposes. Only the keys need
  one. Now attention turns Q, V and its result, ~480 blocks of 16 x 16 a
  layer at 128 tokens (~60k of ~750k cycles a layer), and the layernorms
  and input scales add up across registers. Expected ~10% on long texts;
  the write-back, the cut-off numbers and the row scales all change.
- embed without AMX (bert_int8): attention scores as 16-bit integers
  (vpdpwssd, twice the products of f32; attention is a quarter of a long
  text there); a kernel for ARMv8.0 without dot products (SMULL/SADALP).
- embed (short queries, measured 2026-12-22 10:51 UTC): ~2x off the weight
  bandwidth bound; attention (T*T*h, not T*h*h) and the 384x384 output
  product on one thread for short texts; the helper waits 2-7k cycles a
  job (30 jobs an encode): fuse a layer's products into fewer jobs.
- **Plan for the vector_index exploration (2026-12-22 07:30 UTC)**. Facts
  above: r95 must look at the ~3300 rows of the query's data cluster
  whatever the lists; its time goes to the centroid pass (95k cycles),
  the 1-bit scan (109k), 3-bit refine and its loop (~200k) and exact
  distances (100k). Approaches: (A) **ivf_rank** (new method): below
  recall 1, the lists chosen as now, rows ranked by their 1-bit estimate
  alone (no 3-bit stage, no bound tests), exact distances for the best R
  only, R per target from a curve measured at build on sample queries
  (as ivf_probe's nprobe); expected ~2.5x on r95, exact unchanged.
  (B) **a level above the centroids** (ivf2): ~64 groups of lists, a
  query scores the groups, then the lists of its nearest groups only;
  the estimate takes unscored lists from their group's bound; saves most
  of the 95k for every target (also exact, which then needs group bounds
  for its proof). (C, unusual) **sign-code graph**: within the lists read,
  no scan at all: a small kNN graph over each list's members by Hamming
  distance, walked from the members nearest the query's projection;
  likely poor in a 384-d blob where distances concentrate. Start with A
  (exp/vector_index-rank), then B; C only if A and B leave the rows as
  the main cost.
  First measurement for A (06:55 UTC, scratch build, 1M bench data, 210
  r95 queries): share of the true top 10 among the best R rows of the
  lists read, ranked by the 1-bit estimate: R=10 0.31, 20 0.45, 40 0.61,
  80 0.77, 160 0.89, 320 0.96 (too weak alone: ~300 exact distances); by
  the 3-bit estimate: R=10 0.77, 20 0.95, 40 0.99, 80 1.00. So A becomes:
  1-bit estimate keeps the best ~500, the 3-bit estimate ranks those, and
  exact distances only for the best ~25-40 (now 1075 refined, 115 exact),
  R1 and R2 per target from a build-time curve.
  The centroid pass (07:00 UTC, same scratch build): of ivf_est_begin's
  ~100k cycles, the int8 means of 2000 lists x 384 take 78k (768 KB read
  per query: bound by memory), the 256 spread rows 10k, the query in
  bytes 3k. B (a level above, ~250 lists scored) would save ~65k for
  every target; 4-bit means would halve the bytes.
- **Finer lists do not split a query's data cluster (measured 2026-12-22
  06:50 UTC, 1M bench data, tools/vq.py, nlist set by a temporary
  MINIDB_IVF_LISTS in a scratch build)**: nlist 2000 / 8000 / 16000: r95
  362 / 753 / 1173 us, exact 558 / 1063 / 1491 us per query (the centroid
  pass grows with nlist). EXPLAIN: at 8000 lists r95 and exact both read
  22-29 lists and the same ~3300 rows as at 2000 (6 lists); ivf_probe's 8
  nearest lists already hold 2600-3100 of them (k-means keeps a data
  cluster in a few big lists). So the plan "sublists inside lists" cannot
  cut the rows of r95: every partition of the 384-d blob is about as near
  as the others. What r95 can cut is the work per row (1-bit scan of
  ~3300 rows, 3-bit refine of ~1000, ~118 exact distances) and the fixed
  costs (the centroid pass over 2000 lists; the statement path is ~18 us
  of which the 384-float literal is 5.2 us, fast build, measured with a
  100-row table). Next: per-phase times at 1M in the fast build, then
  (1) r95 ranking by int8 (VNNI) over the cluster's rows with exact
  distances only for the best ~2k, (2) a level above the centroids.
  Phase times of an r95 query (06:55 UTC, rdtsc in a scratch build of
  ivf_walk.c, 1M bench data, 410 queries, fast build, 2.1 GHz TSC): the
  walk 646k cycles (308 us): ivf_est_begin (centroid pass) 95k, bits_query
  12k, 1-bit candidates of 3350 rows 109k (32 cycles a row), refine of
  1075 rows by 3 bits ~90-130k, 115 exact distances ~100k (870 cycles
  each: the rows' f32 vectors are scattered), the loop over ~2000
  candidates besides those ~100k, first-k pick 18k, est_enough 13k. With
  WHERE cat = 7 (1%): 249k cycles (begin 65k, candidates 54k, 22 exact).
- **Where an r95 query's instructions go (2026-12-22 06:25 UTC,
  callgrind, portable build, 20k x 384, 2000 queries)**: per query ~370k
  in scan_vec_topk: centroid and spread dots (ivf_dots x2, float: the
  fast build uses bytes) 72k, ivf_est_begin itself 21k, bits_refine 57k
  (46 calls), query bit planes 39k (after the 06:09 change, was 83k),
  exact distances of candidates (flush/ivf_exact, 36 a query) 37k, sign
  scans 28k, argmin 12k, est_enough 11k, literal parsing (decimal_quick)
  33k. Small: ivf_est_begin zeroes 7 x nlist floats (only qc's padding
  needs it: ~2 us at nlist 2000). The time table for the 1M case is
  Next 0 in PROGRESS.md.
- **Correlated subquery runs (tried 2026-12-22 05:40 UTC, not kept)**: a
  run of `(SELECT x FROM s WHERE s.k = t.k)` costs ~6.2k instructions
  (callgrind, portable build; SQLite ~130 ns a run, minidb ~0.5-1.2 us)
  after the rowid lookup (2226 -> 25 ms for 20k runs): binding again
  ~1.5k (name lookups, strlen, ascii_casecmp_n), check_unrun ~0.5k,
  select_on_rows set-up ~0.5k, arena/malloc. Skipping check_unrun after
  the first run: 14.2 -> 13.7 ms median (5 alternations, 3.5%: below the
  5% rule). Next: keep a run's bound result columns, names and
  affinities on the Select when its sources are the same tables (no
  CTE, lateral or fts5 source), so later runs skip binding and set-up.
- **REAL -> text as SQLite 3.52+ (solved 2026-12-24 02:30 UTC, in
  realtext.c)**: found with Python's sqlite3 as the oracle, by its answers
  only. The digits (`printf('%!.30g', r)`): r = m * 2^e with m's highest of
  64 bits set, times a power of ten of 64 bits (the exact one cut off), the
  high 64 bits of the product shifted to one bit more than needed, that bit
  rounded up: 18 or 19 digits, equal for 160,000 random doubles of every
  size. The text: those rounded to 17, unless digits 15-16 are 99 or 14-16
  are 000 (from 1e17 on 14-15 are 00) and the shortened number reads back.
  2.6 million values in 11 classes: 0 differ (before: 1-7% of a class).
  10 ns a number faster than the exact 192-bit arithmetic it replaces (1M
  short ones 100 -> 97 ms, quotients 112 -> 99 ms with the statement).
  Rows (--json) get 15, 16 or 17 of these digits, the fewest that read back.
- **Vector literal parsing (tried 2026-12-22 01:45 UTC, dropped)**: a
  query with a 384-float literal costs ~19.6 us on a 1-row table against
  1.4 us for `SELECT n` (5-8 us of it parsing the floats, 13-20 ns each;
  the reader, lexer copy and the rest the remainder). Tried: commas found
  first 16 bytes at a time, then every number read on its own (no number
  waits for the previous one's end): 5.3 vs 5.5 us per literal (5 runs
  each, alternating), too little for 45 more lines. The per-number SSE
  conversion itself (~27 cycles) is what costs; a statement path of
  ~10 us would need a parser of ~5 ns per number and less around it.
- **r95 far below exact (SPEC stage 11, 2026-12-21 21:40 UTC)**: the
  bench's 1M clustered vectors put a query's top 10 into one data cluster
  of ~3300 rows that k-means split into 5-7 lists, and exact search proves
  them after those lists: r95 236 us vs exact 418 us vs scan 900 us per
  query, need 10x. Approaches: (a) within the lists, rank by 1-bit codes
  and stop by the estimate of what the unread *rows* (not lists) can hold,
  re-ranking only ~20; (b) a small graph per list or over the centroids
  (HNSW-like) to reach the right rows without scanning 3300 codes; (c) 4-bit
  centroid means or a two-level coarse quantizer for the 49 us centroid
  pass; (d) a faster literal parser (13 us per 384-float literal) and less
  statement overhead (~50 us around vindex_topk). Measure with
  /tmp-style per-phase rdtsc counters (walk: begin, candidates, refine,
  flush, next) and tools/ab.py --bench vec1m_r95,vec1m_exact.
  Tried 2026-12-21 21:55 UTC, no gain (one process, the old and new way
  switched per batch, 12 alternations): the int8 list copies as a last
  filter before the exact distance (it never dropped a row: the 3-bit
  estimate had already left only rows within its error of the k-th), and
  ranking by the int8 copies instead of exact distances below recall 1
  (r95 300 vs 302 us, f10 210 vs 204, recall the same). Counted per r95
  query: 6.3 lists, 3367 rows by signs, 1984 pass, 1074 refined by 3 bits,
  118 exact distances.
  Plan for the exploration (written 2026-12-21 22:50 UTC): the work of r95
  must shrink about 8x while the exact search keeps its proof over the
  same 6 lists. (1) Finer lists inside the lists: each of the 2000 lists
  split into ~8 sublists by its own small k-means (centroid, radius, the
  same estimate statistics), rows stored sublist by sublist; r95 reads
  sublists in the order of the estimate (top 10 are in ~5-10 of ~48
  candidate sublists: ~500 rows instead of 3367), exact keeps reading
  whole lists. (2) The centroid pass (47 us: 768 KB of int8 means from
  L3) through a level above: 64 groups of lists, their lists scored only
  for the ~8 nearest groups (~250 of 2000), with the estimate for the
  unscored lists taken from the group's statistics. (3) A literal parser
  and statement path for 384 floats in ~5 us. Target: ~40 us per r95
  query against ~400 us exact; measure with /tmp/sb-style vq5.py (one
  process, old/new switched per batch) and tools/spec_ratios.py.
- **Stage 11 recall targets (exploration from 2026-12-21 00:05 UTC)**.
  Facts (full vec1m, 1M x 384, 2026-12-20 23:22 UTC): the bench data is
  clustered; exact ivf reads ~6 of 2000 lists (~3300 rows) per query:
  0.46 ms/query in the session that built it, scan 16 ms/query; filters:
  10% 1.3 ms, 1% 0.5 ms, 0.1% 0.7-0.9 ms (filter first over column copies,
  then the int8 pass); targets 0.95/0.99/exact all answer exactly. SPEC:
  r95 10x and r99 3x faster than "an exact search" (vs the scan we pass;
  vs our exact ivf, r95 would need ~46 us incl. parsing a 384-float
  literal), and 0.1% filter at least as fast as no filter (fails now).
  Approaches: (a) **ivf_probe**: lists in centroid order, stop after
  nprobe(target) lists (calibrated at build on sample rows as queries:
  smallest nprobe whose recall >= target + margin), int8 ranking of
  members, exact re-rank of the best R; filters: members tested on the
  column copies (colcache values by position) while walking, nprobe
  scaled by 1/selectivity until k pass, filter-first below ~0.5%;
  (b) **ivf_slack**: today's exact walk, stopping when the next list's
  bound exceeds kth * (1 - s(target)) (s learned at build); (c) **hnsw**
  (graph: fast queries, slow build: 1M on 2 cores likely over budget);
  (d) per-query overhead: vector literal parsing (384 parse_double),
  centroid scoring (2000 x 384 bf16), output; measure with qtime-style
  per-statement timing on a 1M file (tools to write).
- **Filtered top-k (speed step 2026-12-20 22:50 UTC, dropped)**: quick
  vec1m_r95_f10 (100k x 384, cat < 10 keeps 10k rows) costs ~0.4 ms per
  query against ~0.07 ms unfiltered (gprof: cand_run 0.25 ms self = the
  4-bit pass over ~9k scattered rows, ~2.9k int8 bounds). Tried: seeding
  the first block's cut from the k-th smallest 4-bit upper bound (instead
  of int8 bounds for the whole first 1024-row block): 2000 queries 1.24 /
  1.27 / 1.16 s before vs 1.18 / 1.27 / 1.30 s after (noise; the block is
  only 10% of the rows) -> undone. The real gain is in the ivf: probe
  lists and test the filter on column copies (the stage 11 exploration).
- **Bulk load (speed step 2026-12-20 23:00 UTC, dropped)**: callgrind of
  100 INSERTs x 1000 rows into a file: 4.4k instructions per row, flat
  (parse 34%: parse_literal_row 450/row, parse_double 380/double via a
  128-bit division; store_commit 32%: add_change/enc_value ~110 per value,
  bt_apply 16%; row_new/xmalloc 9%); file mode 68 ms vs memory 30 ms.
  Tried Clinger's fast path in parse_double (w <= 2^53, |e10| <= 22: one
  exact multiply/divide; 20k random literals parse identically): 29.9 ->
  ~29.5 ms (noise) -> undone. Bigger levers: encoding rows once (insert)
  instead of again in add_change; single_inserts (~90 us per commit)
  already syncs once (the meta lists the commit's pages with checksums),
  so what is left there is the commit's own work.
- **Prepared statements without parsing (2026-12-20)**: copy the parsed
  AST per run (a deep copy of Select/Expr into the statement arena,
  parameters as literal slots) instead of parsing the text again; and
  a JSON fast path for {"run": name, "params": [...]} lines. pk lookups
  are harness-bound (~3.4 us/line, engine ~1.9 us incl. parse 1.1 us),
  so measure the whole pipeline.
- **AMX kernel efficiency (2026-12-20 microbenchmarks, /tmp-style probes,
  2 cores @ 2.3 GHz)**: TDPBF16PS with all operands in L1 runs at ~14
  cycles (585 MACs/cycle); mm_tiles reaches 200-270 MACs/cycle on the
  minilm shapes (T = 130). Without the f32 write-back: 230-350 (the
  write-back is 10% of 384x384 and ~30% of 384x1536 with f32 outputs).
  Blocks of 12 k-steps with stores: 16 cycles/TDP from L1, 20-29 when
  the operands come from L2 (kb 24/48). X in tile order (contiguous 1 KB
  tiles), columns-outer order and chunks of 2/4/8 row blocks: within
  +-10% of each other (noisy). A real gain needs a brgemm-style kernel
  (K-blocking that keeps one operand in L1 for kb = 48, write-back
  overlapped with the next block's products, bf16 outputs for Q/K/V in
  the layouts attention packs): an exploration item for embed.
- **Rejected (2026-12-20): packed model tiles cached in a file next to the
  database** (PATH-embed-minilm.cache, mmap'd at start: first embed()
  ~15 -> ~6 ms by estimate). The tests' `size grow-at-most` sums every
  file starting with the database name: a 21 MB cache created by the
  first embed() after a `size mark` would fail stage 10 size checks.
- **First embed(): f32 forward while the tiles pack** — tried 2026-12-20
  evening, not kept: a packer thread of its own and texts of <= 16
  tokens in f32 until it is done: fresh-process first embed medians of
  11 17.6/23.8/23.5 vs 17.1/22.0/20.2 ms before (3 threads on 2 cores:
  the packer slows the f32 forward); pure bert_f32 is only ~3 ms faster
  (15.8-16.5 vs 18.6-21.7 ms), and packing after the first query would
  make the next queries (embed_query) wait or run in f32. (Before: after
  the tokenizer thread the first embed is tokenizer || pack ~10 ms + AMX
  forward 1 ms; packing is memory-bound (42 MB f32 read, 21 MB bf16
  written; 2 threads no faster than 1). The f32 path reads the mapped
  weights once (~4.8 ms with faults), so the first query in f32 while a
  helper packs could save ~2-3 ms; later queries must not wait.
- **Residual 4-bit codes (next vector_scan exploration)**: far queries
  (hybrid's embedded texts over the synthetic vectors) read all int8
  codes because the 4-bit pass keeps 17-60% (error bound |q||e|, e ~
  0.13, wide next to the spread of distances). Coding r = x - c (c = the
  row's k-means centroid; q·x = q·c[list] + q·r, one table lookup per
  row, rows stay in place) shrinks e to ~0.05-0.07. Simulation
  (tools/sim_resid4.py, 100k base vectors, 30 hybrid query embeddings,
  cut = 50th exact distance + 0.01): kept median 0.38 (absolute codes)
  -> 0.073 with 300 lists, 0.035 with 600 lists. Would read ~205 instead
  of 384 bytes per row on far queries (~2x); near queries keep fewer.
  Clustering cost: ivf's AMX assignment (~0.25 s per 200k) or reuse the
  ivf lists when an index exists. Where (2026-12-20 layout): 4-bit
  coding in vcache.c (code4_row), the 4-bit pass in vcache_scan.c
  (four_block: 16 rows per step, four_lb16 bounds in doubles; a residual
  term adds q·c[list] per row before the bound), ivf build/assignment in
  ivf.c (ivf_int.h for the list layout). Far queries take the scan path
  (vecscan.c: ivf detects them and falls back), so the residual copy
  belongs to the VCache, with its own centroids when no index exists.
- Keyword per query kind (2026-12-20, 200k docs, us per query incl. the
  harness): word 77, word + top word 78, OR 121, phrase 85, prefix 279,
  NOT 404 (60k candidates scored one by one in fts_match_topk's "one"
  path). Block-max or (tf, length) classes for single-term scoring would
  skip most of them: the keyword exploration.
- Warm-up (2026-12-19 23:30): the first ~6 vector queries after a setup
  are 1.5-2x slower (candidate pass 3.1 -> 1.8 ms, same queries
  repeated), in memory and file mode, with or without a 3 s pause; no
  page faults in the pass; not THP (madvise mode, none in use). The full
  vec_exact runs only 10 queries, so half of them pay it. Cause unknown
  (VM frequency? prefetcher state?): measure with perf when available.
  Hybrid per query (memory mode, medians of 5): 11.5 ms = vector part
  8.3 + embed 1.7 + keyword 0.25 + rest (CTEs, semi-join, joins) 1.3.
- Range aggregates (2026-12-19): `count(*), sum(grp) WHERE val BETWEEN a
  AND a+5` over 1M rows reads ~3500 scattered rows through the index:
  250–446 µs per query vs 31 µs for the `ORDER BY val LIMIT 10` half; it
  is 93% of the range benchmark. Tried (22:45, dropped): rows' values
  taken from the numeric column copies (kind + number arrays) instead of
  the rows, with the positions' copies prefetched 8 ahead: 860–1270 µs vs
  250–330 µs — scattered positions make 4 misses per row in the copies
  (2 columns × kind and number) against 2 prefetched ones in the row
  path; copies only pay for dense scans. Answers were equal
  (tools/probe_colagg.py, kept: aggregates vs sqlite3). Next idea: a
  covering index (val, grp) answering from the index entries, or a
  per-index copy of the needed columns in index order.
  Superseded 2026-12-20: the copies by position do pay once the steps
  are inline and the copies prefetched 16 ahead (aggscan.c: 109.9 ->
  26.5 ms per 500 range aggregates; "aggregate: slice aggregates").
- Tried, no gain (2026-12-20 00:05): whole-row prefetch in the int8
  bound loop for WHERE-scattered rows (vec_filter1-like, 50 queries, 5
  alternations: 543-675 vs 548-685 µs per query); the bounds are ~0.17
  ms of ~0.6 ms there (gprof), the rest is statement work (the 384-number
  literal, WHERE copy scan, exact re-rank).
- Tried, no measurable gain (22:00): f32 AVX-512 layernorm instead of
  double sums (embed 604 vs 623 ms, 1201 vs 1186 ms single-thread: noise;
  cosine 0.99996 vs 0.99997) — not kept.
- Tried 2026-12-19 21:30–21:55 (no gain, not kept): a 16×64 table of the
  bm25 quotient for small counts and row lengths (NOT 278–326 vs 289–352
  µs: the division is not the cost); the int8 candidate loop with the VNNI
  kernel inlined (far queries 9103 vs 8990 µs, 5 alternations); prefetch
  distance 0 or 32 instead of 8 rows in the int8 scan (8.5–11.8 vs
  7.1–8.9 ms per hybrid vector query: 8 stays).
- Kept the same evening: WordPiece ASCII table (per byte, what the full
  normalizer/pre-tokenizer does, computed once with the same functions;
  2000 potion texts 43 → 34 ms), potion rows summed with AVX2 into the
  double accumulators (same order, bit-identical; 34 → 25 ms; full
  embed_docs_potion 0.072–0.087 → 0.042–0.046 s), JSON integers without
  strtod (tokenizer.json 3.9–5.4 → 2.8–3.5 ms of the ~21 ms first
  embed()), keyword ORs/ANDs over words scored from the posting counts
  (OR 132–221 → 77–107 µs).
- First embed() (2026-12-19 23:55, wall 16.5 ms from exec): before
  main ~3.7 ms (exec, loader, exit), tokenizer 3.9 ms cold (2.6 warm:
  JSON parse 1.5 + vocabulary 1.0), weights mapped + packed on both
  cores 7.5 ms (touching the 88 MB mapping alone: 2 ms; file THP:
  MADV_COLLAPSE gives EINVAL here), forward 0.9 ms. Tried: tokenizer
  loaded on its own thread during packing: 17.3 vs 17.6 ms median of 15
  (no gain: packing already uses both cores). Not kept.
- First embed() after start (~21 ms here): tokenizer.json parse ~3 ms +
  vocab hash ~1 ms, weights paged in and packed to bf16 tiles ~10 ms
  (page faults on the 88 MB mapping; MAP_POPULATE no gain), forward ~2
  ms. A binary vocab cache or packing only the layers in use first would
  be next.
- GROUP BY (2026-12-19): one integer group term now uses an int64 open-
  addressing map (1M-row group_by 81 → 60 ms per query); the rest is the
  tree-walking evaluator (grp % m, agg args per row): batch evaluation or
  bytecode would be the next step (engine exploration). 2026-12-20:
  aggregate steps without the general path and column/literal operands
  without an eval_expr call: 908 → 567 instructions per row (-28% time);
  left: agg_step ~64 per call, select_grouped 150, eval_expr 89 (grp %
  m), scan_next 70, text min() 66.
- Tried and dropped (2026-12-19 19:30, no gain within noise): sq8 coding
  kernels in AVX-512 (first query 54 → 51 ms, memory-bound); exact
  7-byte text prefixes in the column index (lookups 13 → 16 µs: the walk
  over the matches had been loading the rows the scan reads next);
  tile-major activation layout for AMX (products −3%); a bitmap union of
  prefix postings.
- single_inserts: two fdatasyncs per commit (data, then meta) are ~85% of
  each insert (177 µs); a checksummed log (one sync per commit) would be
  a storage method of its own.
- filter_scan next: columns for `col IN (…)`, `BETWEEN`, `IS NULL` and
  text equality (dictionary codes); SIMD for the integer compare (gcc
  does not vectorize the compaction loop); one shared row snapshot for
  all caches of a table (vcache, colcache: each holds its own refs).
- **Plan for the embed exploration (2026-12-19 17:35 UTC; (1) done: bert_amx)**: full
  embed_docs minilm 60 s / 2000 texts (~1.45 G multiply-adds per 100-word
  text; the AVX2 f32 kernel runs ~24 G/s per core). SPEC allows cosine
  ≥ 0.99 per vector (0.995 average). (1) `bert_amx`: linear layers on AMX
  tiles (TDPBF16PS, 16×16 f32 += 16×32 bf16 · 32×16 bf16; weights packed
  to bf16 tile layout at load, activations rounded to bf16 per product,
  everything else f32): ~0.5 T multiply-adds/s per core in theory; only
  on CPUs with AMX (Sapphire Rapids+), needs the Linux XTILEDATA
  permission. (2) AVX512-BF16 `vdpbf16ps` with the same bf16 weights: ~2x
  f32 FMA, more CPUs. (3) int8 weights (per-row scale) × int8 activations
  (per-token scale) with VNNI or AMX int8: 4x fewer weight bytes, risk of
  activation outliers. Expected order: 1 > 3 > 2 in speed, 2 > 1 > 3 in
  accuracy.
- vector_scan sq8 next steps: (a) a 4-bit first pass (high nibbles as a
  separate plane, 192 bytes per row at 384 dims): bounds ~16x wider, so
  it only pays when most rows are far from the k-th distance — measure
  how many rows the nibble bound keeps on the bench data first; (b) the
  int8 codes inside ivf lists (a list scan reads codes, exact re-rank of
  the survivors); (c) keep the codes in the file so reopening skips the
  ~0.25 µs/row coding; (d) the scan is memory-bound at ~11 GB/s on codes:
  codes contiguous in rowid order already, so only fewer bytes help.
- Planner order (2026-12-19 16:05, dropped attempt): automatic indexes
  carrying every column the query reads (as SQLite's AUTOMATIC COVERING
  INDEX, extras in table order) and lookups at any table size made
  tools/probe_join_order.py worse (12/13/17 -> 18/14/20 order differences
  of 240); SQLite's extra-column order or its choice to scan small inner
  tables differs. Not committed.
- embed: a cache of recent embed(text, model, purpose) results: BUILT
  2026-12-20 (see "embed: recent results" below).
- embed: AMX bf16 tiles (this Xeon has amx_bf16/amx_int8; Linux needs
  arch_prctl(ARCH_REQ_XCOMP_PERM)) or AVX512-BF16/VNNI int8 weights: SPEC
  allows cosine ≥ 0.99 per vector (0.995 average), so bf16/int8 products are
  admissible; the f32 AVX2 kernel is already ~63% of its FMA peak, so only
  narrower numbers can make minilm much faster. An exploration item.

- vector_index approaches not built yet (from the 2026-12-19 plan; ivf
  and sq8 are done, see their sections): `hnsw` graph (M = 16, ef ~ 64):
  best latency for unfiltered approximate queries, but slow to build
  (200k × 384 ~ tens of seconds on 2 cores), memory heavy, awkward with
  filters, not exact; 1-bit sign codes (48 bytes per vector) need an
  error term too large for rigorous bounds, so only as an approximate
  method or a pre-filter before sq8; IVF + codes in lists (IVF-RaBitQ-like).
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
Second round (2026-12-19 21:00–21:30, exploration; per kind, 99 queries
over 200k docs, µs each: term 70, AND 80, OR 196, NOT 710, prefix 533,
phrase 1269 before):
- One-phrase queries: bm25's phrase count already tests every candidate
  row; it now keeps the rows that hold the phrase and the top-k scores
  only those (phrase 1.29 → 0.9 ms); phrase candidates memoized per index
  state (FqPhrase), forward rows prefetched 16/32 ahead.
- Pair postings (new): rows where term a stands right before term b in
  one column, with counts (pairs in 1–2 rows inline; 392k distinct pairs,
  2.0M postings for 200k docs), built with the index at insert time. A
  2-word phrase gets its rows, IDF count and frequencies from one lookup
  (bm25 arithmetic unchanged, bit-identical); longer phrases intersect
  pairs. Phrase 0.9 ms → 50 µs; setup +0.24 s and +44 MB per 200k docs
  (MINIDB_FTS_PAIRS=0 switches it off).
- One word / a NOT b: scored straight from the posting counts without the
  bag tree walk; running k-th score instead of storing every score (NOT
  0.71 → 0.29–0.34 ms).
- Prefixes: the words' rows united through a bitmap of the table's rows
  (many rows) or pairwise in a balanced tree, counts through a row →
  candidate map instead of one merge per word (prefix 0.53 → 0.26–0.37
  ms; an earlier bitmap-only attempt had shown no gain while the per-word
  count merges dominated).
- Bug found by probe_fts_topk (seed 3, 400 rows): `x MATCH 'a NOT b'`
  dropped rows holding b in another column (the narrowing subtracted b's
  rows of every column); the tree is restricted to the column first now
  (unittests/sql/fts_col_not.sql, equal to sqlite3).
Full keyword medians of 3: 0.103 → 0.067 → 0.032 s; hybrid unchanged
(its vector part dominates). Kept: all on by default.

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
AMX placement (2026-12-19 18:45): with AMX, the k-means rounds and the
row placement score every centroid at once on bf16 tiles (64 rows per
product, argmax in f32; exact r computed after), instead of the coarse
groups. Full bench, 3 alternations vs MINIDB_IVF_NO_AMX=1: build
0.49/0.50/0.63 → 0.45/0.45/0.44 s, and the better placement (nearest of
all centroids, not of 3 groups) makes queries faster: vec_index_query
0.075/0.075/0.093 → 0.049/0.047/0.060 s, filter50 0.035/0.034/0.041 →
0.022/0.021/0.028 s; probe_vec_index equal to flat.
Early check (2026-12-19 18:55): before reading rows, the k-th distance
is at most min over lists of d(q, c) + r[k−1] (each list's k members
nearest its centroid); when the annuli that bound leaves hold > n/4
rows the query goes straight to the scan (before: after testing n/16
rows, ~6.7 ms of CPU per far query). Hybrid's real-text queries against
the clustered bench vectors: vector part 16.6 → 8.9 ms per query, full
bench hybrid 0.62/0.74 → 0.40/0.38 s; in-distribution queries keep the
index (2 of 894 lists, 614 rows tested).
int8 bounds in the list walk (2026-12-19 20:00): when the column's sq8
copy exists already (a scan built it; ivf never builds one), each member
first gets its int8 lower bound; one above the current k-th distance is
skipped without reading its row (or testing WHERE). Full bench, 5
alternations: vec_index_query 0.082/0.094/0.075/0.091/0.090 →
0.051/0.043/0.046/0.056/0.076 s, filter50 0.042/0.044/0.035/0.041/0.040
→ 0.026/0.023/0.025/0.025/0.041 s (the bench's vec_exact builds the copy
first); probe_vec_index (20000 rows) equal to flat. Then CREATE VECTOR
INDEX … USING ivf builds the copy too (IVF-SQ8; tables of 16384+ rows):
alone, the build takes ~0.05 s more (0.31–0.35 → 0.39–0.42 s) and the
queries are faster without an exact search first; hybrid's first query no
longer codes the table (30 queries 12.6–13.1 → 11.6 ms each).
Build (2026-12-19 18:50): the argmax over 894 scores per row in AVX-512
(was a scalar loop: 0.26 s of CPU) and the k-means rounds' labels on all
cores: CREATE VECTOR INDEX on 200k × 384 0.46 → 0.23 s alone; full bench
build, 3 alternations: 0.59/0.59/0.51 → 0.31/0.37/0.31 s.

## vector_scan: sq8 (vcache.c)
Idea: keep a compact copy of a VECTOR column for the no-index top-k
scan: per row int8 codes of the unit vector (cosine) or the vector (l2),
the scale, and the exact norm of what the codes miss (measured in doubles
on the stored codes, rounded up). The query becomes int16 codes with its
own error. One pass over the codes gives every row a rigorous distance
interval [lb, ub]; the k-th smallest ub caps the answer, so only rows with
lb ≤ that cap get exact f32 distances (the f32 path, unchanged). Answers
are the f32 method's by construction; the slack (1e-6 plus relative
terms) covers the float rounding of the distance kernels.
Results (2026-12-19, 2 cores Xeon @ 2.30GHz, 200k × 384 bench data):
100 queries 2.5–2.8 s (f32) → 0.90–0.98 s, out-of-distribution queries
2.8 → 0.90 s; ~200 rows (in-distribution) or 40–60 (random) re-ranked.
Full bench, 3 alternations, medians: vec_exact 0.264 → 0.148 s,
hybrid 1.83 → 1.33 s; vec_index_* and filter1 (2000 rows: below the
16384-row threshold) unchanged within noise. The first query codes the
table: 120 ms with scalar double sums, 50 ms with AVX2 kernels (stat:
|x|² in f64 lanes + max; code: codes and error in one pass). AVX-512
dot no faster than AVX2 (memory-bound: ~11 GB/s over the codes).
Found on the way: a row updated twice between two queries can get its
old address back from malloc, so "same Row pointer" looked unchanged and
the cache went stale (vector_scan_sq8.sql); the cache and ivf entries now
hold a reference on their rows (as the FTS forward index does).
Strengths: exact, ~3x faster scans at a quarter of the bytes; works for
filters (on the kept rows), DESC (bounds negated) and l2; upkeep
re-codes only changed rows. Weaknesses: +25% memory of the vector bytes
(+12–20 bytes per row); the first query pays the coding; any NULL, zero
(cosine) or wrong-sized vector in the column disables it (as f32's fast
path); only from 16384 kept rows.
Decision: new default (better overall, no slower anywhere); f32 kept.
Coding prefetch (2026-12-19 19:50): the coding pass prefetches row
headers 32 and vectors 8 rows ahead, as the f32 scan does: first query
(coding 200k × 384 + the query) 57–67 → 48–50 ms, 4 alternations.
Bulk loads code at once (2026-12-19 20:10): an INSERT of 16384+ rows
(or of an eighth of a table that big) codes the cosine copy of its
vector columns before returning, as part of storing them, so the first
exact search no longer pays ~50 ms: full vec_exact medians of 3
0.123 → 0.081 s, setup +0.05 s. Not done for single-row inserts (the
sync walks all rows) or at file open (open_* benchmarks).
Where the time goes (20:20): bounds were ~5–7 ms of a ~7 ms query;
in-place, the bare int8 dot loop alone took 4.0 ms on 2 threads and
7.5 ms on 1, near the machine's read bandwidth (bw test 14 GB/s per
thread, 18–28 GB/s on 2, varying by hour): the scan is memory-bound,
so a faster kernel alone (VNNI, below) gave only 5–10%.
VNNI int8 kernel: vpdpbusd takes unsigned × signed bytes, so the int16
query is split as q = 256·(h − 128) + l: three vpdpbusd per 64 dims
(h, l, Σc) instead of widening the codes (MINIDB_SQ8_NO_VNNI=1: the
AVX-512BW kernel). Lane sums wrap mod 2³², exact while a lane's true
sum fits in int32 (blocks of 4096 dims).
4-bit first filter (20:30, default on VNNI processors): each row also
gets 4-bit codes (−7…7 for the best of three clip scales, error measured
on the stored codes, nibbles: byte j of a 128-dim chunk = dims j and
j + 64) and its own error; the query is split into two signed bytes
(±32639 so the high byte fits). The scan goes in blocks of 1024 rows:
4-bit bounds for all, int8 bounds only for rows whose 4-bit lower bound
reaches the running k-th int8 upper bound (rigorous: that running cut is
≥ the final k-th distance). A block keeping more than a quarter of its
rows (a query far from everything, e.g. hybrid's embedded queries over
the synthetic vectors) pauses the 4-bit pass for 1, 2, 4 … 64 blocks;
without that pause hybrid was 25% slower (35% of rows went on to int8).
Results: 200k × 384, 100 queries 5.0 → 2.4 ms each (4-bit keeps ~3500
rows, int8 ~200); full bench 3 alternations, medians: vec_exact 0.069 →
0.030 s, hybrid 0.381 → 0.386 s, other vector benchmarks within noise;
setup +0.05 s (4-bit coding), +50% memory for the copies (192 + 8 bytes
per 384-dim row). Bench data: each query has ~600 rows within cosine
0.2 and all others beyond 0.7, so 4-bit bounds (±~0.1) cut well; real
embeddings are less separated (more rows go on to int8, never wrong).
Probe equal for dims 8–1000 (probe_vec_index --dims), both builds.

Kernel and survivor reads (2026-12-19 23:15, kept): per row Σ codes
stored (dims ≤ 512 on VNNI), so the int8 dot needs two vpdpbusd per 64
dims instead of three and sums in int32 (the true q·c fits: 512 × 32767
× 127 < 2³¹; wrapped lane sums still give it); the 4-bit pass's
survivors prefetch every line of their int8 row (scattered rows: the
hardware prefetcher does not stream them; one line was prefetched
before). Measured as the candidate pass alone (clock around
cand_pass, 30 hybrid vector queries × 6 = far queries, 4-bit keeping
17–60%; 200 vec_exact-like near queries keeping ~2%), 5 alternations,
median of medians: far 8.81 → 6.89 ms, near 3.11 → 2.38 ms (the machine
was in a slow phase; 4 of 5 and 3 of 5 rounds better). Full benches
vec_exact/index_build/index_query/filter1 within noise. Microbenchmark
(200k × 384, 2 threads, with the bound math): 3 dots + int64 2.61 ms,
3 dots + int32 2.46, 2 dots + Σc 2.47 — the kernel is near the memory
bandwidth (31 GB/s) in isolation; minidb's pass is ~2x that (heap,
candidates, 4-bit blocks). Tried in the same series, not better within
noise: pausing 4-bit when a block keeps 1/8 instead of 1/4 (far 6.77 →
7.31 ms), and both together (6.57). MINIDB_SQ8_NO_4BIT=1 on the far
queries: 6.6 vs 6.9 ms (4-bit costs little there now).

## embed: bert_amx (amx.c)
Idea: the processor (Xeon @ 2.30GHz, Sapphire Rapids class) has AMX:
TDPBF16PS multiplies a 16×32 bf16 tile by a 32×16 bf16 tile into 16×16
f32 sums, 8192 multiply-adds per instruction. Weights are packed once at
load into tiles (W row n = tile column n, input pairs interleaved: the
layout the instruction reads), activations are rounded to bf16 per
product, sums stay f32; layernorm, GELU, softmax and pooling stay f32.
Linux must grant the tile state first (arch_prctl ARCH_REQ_XCOMP_PERM).
Results (2026-12-19, 2 cores): kernel alone 250–280 multiply-adds per
cycle for 384×384 and 384×1536 (~140–230 for 1536×384: the f32 outputs
are 4x larger), vs ~10 for the AVX2 f32 kernel. Steps, quick
embed_docs_minilm (200 texts): f32 5.6–6.5 s; linear layers on tiles
1.5–1.7 s; + attention on tiles (per head: Q rows, K and V packed as
tiles, scores and probabilities in bf16) 0.86–1.03 s; + AVX2 layernorm
(it summed serially in doubles: 17% of the time) and weights outside
the row loop 0.75–0.85 s; + vectorized Q/K/V packing 0.73–0.81 s. Full:
embed_docs 55.9/53.4 → 7.05/6.86 s, embed_query 5 → 2 ms. The first
embed() after opening pays the packing: scalar 26 ms, AVX-512 + scatter
11 ms, on both cores ~5 ms (open_embed 15 → ~20 ms).
Accuracy: stage7 worst cosine 0.99997, average 0.99999 (limits 0.99 and
0.995); a pair's similarity moves by ~0.001 (0.7553 → 0.7541).
Strengths: ~8x faster bulk embedding, 2.5x faster query embedding.
Weaknesses: only on AMX processors (others run bert_f32), bf16 weights
take 44 MB more memory for minilm, 5 ms more for the first embed().
Kept (2026-12-19 19:00): rows in chunks of 64 (4 row blocks) outside the
output-block loop, so a chunk's bf16 rows stay in L1 while the weight
tiles pass: 36-product minilm pass (130 tokens) 7.0/7.2 → 6.1/6.2 ms
(chunks of 32: 6.2, 96: 6.4, all rows: 7.0); 200 texts on one thread,
8 alternations: median 1.545 → 1.506 s, best 1.442 → 1.358 s (noisy
machine). Software prefetch of the next weight tiles: no gain (dropped).
Fused GELU (19:05): the first FFN product writes GELU(sum + b) as bf16
straight into the second product's input (AVX-512 GELU in the tile
write-back; no f32 intermediate, no GELU or conversion pass): 200 texts
on one thread, 8 alternations: median 1.60 → 1.49 s, best 1.39 → 1.31 s;
stage7 cosine unchanged (worst 0.99997).
Without tiles (19:40): processors with AVX-512 BF16 but no AMX (or
MINIDB_AMX_NO_TILES=1) run the same bf16 products with vdpbf16ps on the
packed tiles (a tile row = 16 outputs × an input pair; 4 rows × 32
outputs per step, no horizontal sums), attention in f32: 200 texts on one
thread 6.7–6.8 s vs bert_f32 10.0–12.1 s (tiles: 1.3 s); stage7 worst
cosine 0.99998. ivf keeps its coarse-group placement there (the
dot-product kernel made the build 1.1 s instead of 0.64 s).
AMX peak here: 11.5 cycles per TDPBF16PS (~710 multiply-adds per cycle
at 2.3 GHz), loads from L1 included; the kernel reaches 20–40% of it.
Query embedding (2026-12-19 23:45, kept): a short query (~10 tokens)
streams the 22 MB of bf16 weights once (gprof: 83% in mm_tiles), so it
is bound by one core's bandwidth; only FFN products were split (split
when T·in·out ≥ 4M), and the helper slept on a condition variable
between products (waking it costs about what a 384×384 product does).
Now helpers spin up to 100 µs for the next job before sleeping
(pool_wait spins too), and products of ≥ 500k multiply-adds are split
(Q, K, V, O as well): 30 short texts × 7 rounds, three processes
alternating, medians: 1.74 → 1.46 (spin only) → 1.10 ms per embed; in
a faster phase 1.25 → 0.82 ms (split from 100k: 0.86). Embeddings
bit-identical (column blocks of 32 as before); embed_docs within noise.
Tried after it (not kept, below 5%): Q, K and V as one job on one bf16
input (amx_act once, 6 parts): 1.37 → 1.32 and 1.13 → 1.11 ms per embed.
Dropped (2026-12-19 18:30): storing the tile sums straight into the
(row-padded) outputs, starting from bias tiles, instead of a 4 KB buffer
+ AVX-512 bias add: TILESTORED to rows 1.5–6 KB apart is slow (384×384,
T = 128: 28 → 49 µs; 1536×384: 133 → 213 µs). Not committed.
Next: one product for Q, K and V (X converted once), GELU and bf16
rounding fused into the tile write-back of the first FFN product (its
f32 output is the largest), int8 tiles (TDPBSSD) as another method.
Decision: new default (better overall); bert_f32 kept.
Alignment (2026-12-19 20:00): malloc gave the bf16 activations a 16-byte
start, so every 64-byte tile row load straddled two cache lines; with
64-byte aligned activations, weight tiles and forward buffers (xaligned)
the 36-product pass (T = 130) went 5.0–5.1 → 4.5–4.7 ms (hot weights
4.3 → 3.3–4.1 ms). Bench, 200 texts on 2 threads, 7 alternations:
median 655 → 575 ms; quick embed_docs_minilm 0.615/0.593 → 0.530/0.498 s.
Batches (same commit): the texts of one INSERT go through a pass ~512
rows at a time (rows stacked; positions, attention and pooling per text;
MINIDB_EMBED_BATCH_ROWS, 0 = one text per pass; guided scheduling so the
threads end together). One thread: 1080 → 1018 ms per 200 texts
(medians of 5); 2 threads: equal (575 vs 573 ms). Kept as the default:
weights are read from L3 once per batch, which should matter more with
more cores; vectors bit-identical either way. In the same measurements
weights coming from L3 cost only ~10% (36 matrices vs 6 hot ones), and
the products reach ~15–25% of the AMX peak.
bf16 and ranking (20:00): f32 reproduces the stage7 reference orders
exactly; bf16 swaps neighbours whose distances differ by < 0.001 (2 of
~12 search.test queries, 5th place). The tests compare with recall and
SPEC allows "less precise numbers, such as 8-bit weights" (≥ 0.99 per
vector), so bf16 stays; idea: hi+lo split bf16 (3 tile products) if an
exact-order case ever matters.
Int8 (2026-12-19 18:40, branch exp/embed-amx_int8, dropped): the same
2×2 tile blocking with TDPBSSD (64 int8 per tile row: twice the
multiply-adds per instruction). Quantizing activations per token
(AVX-512, 0.4 ms per pass) and weights per output row: products 2.6 ms
vs 4.0 ms per pass of minilm's 36 products at 130 tokens, but stage7
worst cosine 0.989 (avg 0.998) with every linear layer in int8 — below
the 0.99 limit. Per layer: Q 0.99992, K 0.99978, O 0.99990, V 0.99506,
FFN in 0.99651, FFN out 0.99729; Q+K+FFN in 0.99665 (too little margin,
and the safe layers are a third of the work). Would need outlier
handling (per-channel smoothing of activations, or the few outlier
channels in bf16) to come back.

## filter_scan: columns (colcache.c)
Idea: a filtered scan reads every row block (~64 bytes of header and
values per row, a cache miss each) only to reject most rows. A
contiguous copy of a numeric column (kind byte + 8-byte number per row)
lets `col op number` terms reject rows from 9 bytes each, in a tight
loop. Built on first read in blocks of 4096 rows, each block brought up
to date on its own after a change (rows matched by Row pointer, with a
reference held), so a scan that stops early only reads the blocks it
reached. Used by: the vector top-k's WHERE pass (when WHERE is only such
terms), the semi-join filter's level-0 list (hybrid: rows whose key is in
a CTE), and single-table full scans whose WHERE starts with such terms
(only the leading ones: a row they reject never evaluates the rest, as
AND stops; NULL keeps the row, since the rest still runs).
Results (2026-12-19, 2 cores Xeon @ 2.30GHz): 50 filter1 queries over
200k × 384 4.5 → 0.9 ms each; full bench (2 alternations): vec_filter1
0.29/0.21 → 0.047/0.040 s, hybrid 0.90/1.07 → 0.62/0.74 s, nothing else
moved beyond noise. 1M-row table: `count(*) WHERE a = 7` 21 → 2.3 ms,
`a < 3 AND b > 1000` 26 → 4.1 ms, `b > 1400 AND c LIKE …` 29 → 12 ms;
`LIMIT 3` 0.1 → 3 ms when the whole column was read first, 0.2 ms with
blocks. tools/probe_filter_scan.py (rows vs columns, and sqlite3 as row
sets) and the other probes with MINIDB_FILTER_SCAN=columns: 0 differences.
Strengths: large gains for selective numeric filters, no planner change
(scan order unchanged). Weaknesses: 9 bytes per row per filtered column,
first query pays the read (same as one scan); text, IN, BETWEEN terms
not covered yet.
Decision: new default; rows kept.

## filter_scan: copies of expressions' values (computed.c, 2026-12-26)
Idea: what a filter works out per row (a JSON field, lower(), LIKE) costs
50-300 ns a row and is the same for the next query; stored columns cost 1.
The value of any deterministic expression over one table's columns is kept
as a column copy with a number from COMPUTED on; WHERE's terms are rewritten
to name it (`computed_term`), so every user of the copies (searches, scans,
aggregates, groups, orders) has it at once. Rows that change are worked out
again when next read. A value that fails (malformed JSON, 'now') is
"unknown": the row itself is asked.
When: a query is about to work the expression out for most of the rows (the
sample of the other terms says how many they leave) and it costs something:
at once, on all cores; else once earlier queries did so for half the table.
Counting uses alone made a copy for `cat = 'x' AND <JSON>` (3% left):
0.7 → 5 ms the first time; ORDER BY … LIMIT 5, which tests a few rows, too.
Results: see the table; 32 bytes a row and copy (1M rows: 32 MB), 8 at most.
Weaknesses: groups by texts of more than 16 bytes still read the rows; a
pattern that is new each time (LIKE '%…%') is worked out each time.
Decision: default; `stored` (without) and `rows` kept.

## storage_commit: one sync per commit (2026-12-20)
Idea: a commit synced twice (data pages, then the meta page) so the meta
never pointed at pages not on disk. Instead the meta lists the pages the
commit wrote and still uses (page number + 64-bit checksum, up to 337 in
the meta page) and data + meta share one fdatasync; at open, when an
older valid meta exists, the newest one's listed pages are checked, and a
mismatch means the commit never finished (its line was never printed):
the older meta is used and the broken one zeroed. Pages written and freed
again in the same commit are left out of the list (the next commit may
reuse them before a crash). Bigger commits list nothing and sync twice.
Results (2026-12-20, 2 cores Xeon @ 2.30GHz, ext4 on virtio): 3000
single-row inserts with two syncs 0.35-0.47 s, one sync 0.23-0.32 s, no
sync 0.036 s; bench single_inserts medians of 3 alternated 1.457 -> 1.067
s. unittests/test_pager.c covers a damaged listed page, the freed-in-commit
case and the overflow path; fuzz_file 150 rounds and probe_crash_branch
0 problems.
Decision: default (the only commit path).

## embed: first embed() in a fresh process (2026-12-20)
Measured (minilm, AMX): models scan 0.1 ms, tokenizer.json load 4.3 ms,
weight packing 8 ms (2 threads), forward 1.1 ms; potion: copying its 30
MB of rows 15 ms.
- Kept: tokenizer on its own thread during the weight load; packing by
  16x16 dword transposes in registers (byte-identical tiles; the scatter
  version re-packed warm weights in 5.6-6.5 ms on one thread, the
  transpose in 7.2-7.6 ms: both are memory-bound, the gain is the dropped
  21 MB memset); potion rows used in place, prefaulted. Fresh-process
  `SELECT embed('a first question')` medians of 11: minilm 17.2 -> 15.5
  ms, potion 22.6 -> 8.7 ms; embed_docs_potion unchanged (0.040-0.047 s).
- No gain: MAP_POPULATE of the weights file (8.8 vs 8.8 ms load), the
  tiles in one 2 MB-aligned THP region (noise), MAP_POPULATE of that
  region (24 ms: populates 64 MB).
- Not kept: GELU's divide as rcp14 + one Newton step (600 texts, medians
  of 5 alternated 1.538 -> 1.495 s, -2.8%, under the 5% rule; cosines
  unchanged).
- Not kept: prefetching rows in the IVF assignment gather (CREATE VECTOR
  INDEX 200k x 384 medians 0.251 vs 0.251 s).

## vector_index: ivf build time (2026-12-20)
Timing of CREATE VECTOR INDEX over 200k x 384 (2 threads): sample 8 ms,
5 Lloyd rounds 72 ms, assignment 140 ms (per thread: gather of the Row
vectors 37 ms, DRAM-bound; bf16 conversion 5; AMX products 68; argmax
over the 894 scores per row 14; exact distance to the centroid 11),
sorting the lists 14 ms.
- Kept: amx_argmax (amx.c) folds each 16 x 16 block of sums into a
  per-row running best (lane-wise max and block number; first column on
  ties, as the scan) instead of writing the 64 x nlist score matrix and
  scanning it; Lloyd's centroid sums with AVX2 (the scalar loop was not
  vectorized at -O2). Assignment 140 -> 120 ms, Lloyd 57 -> 48 ms; whole
  build medians of 6 alternated 0.272 -> 0.220 s; labels identical
  (unittests/test_amx.c; probe_vec_index 0 differ).
- Not kept: prefetching rows in the gather (0.251 vs 0.251 s).

## embed: static model throughput (2026-12-20)
Per potion text (~600 bytes, ~130 tokens; callgrind, AVX2 build):
tokenizer ~48k instructions, f32/f64 row sums ~45k, hashing the text 3
times (byte-wise FNV, ~2.4k each), SQL text (reader line/column per
byte, lexer quoted loop, literal copy) ~17k.
- Kept: texts of one INSERT split over main + one helper thread
  (static_prefetch, 16+ texts); row sums in f32 (model2vec's float32
  mean; cosines 1.00000); hash_bytes 16 bytes per step + murmur3
  finalizer; memchr in quoted tokens, literal copy in runs, line/column
  by memchr + SWAR. 10k texts in one process 0.144 -> 0.084 s; bench
  embed_docs_potion 0.042 -> 0.033 s (alternated), 0.027 s full run.
- Not kept: the tokenizer vocabulary on hash_bytes (pieces are 2-8
  bytes: no fewer instructions than FNV, 91.9M -> 93.7M for 400 texts);
  the thread alone without the other changes measured 0.033 vs 0.040 s
  (kept as part of the above).

## embed: bert_amx element-wise work (2026-12-20)
Profile of 600 minilm texts (gprof + rdtsc around the attention parts):
mm_tiles 51%, attention 17.5% (of it softmax 51%, K/Q/V packing 19%,
QK 16%, PV 14%), GELU write-back 14%, forward's own loops 7%, layernorm
5.6%. The tests accept cosine >= 0.99; bf16 gives 0.99997, so element-
wise functions only need ~1e-4.
- GELU: erf as an odd degree-17 polynomial on |z| <= 3.2 (tools/
  fit_gelu.py, GELU error <= 7e-5) instead of Abramowitz-Stegun with a
  divide and exp: 600 texts medians of 5 1.606 -> 1.444 s.
- Softmax: max on raw scores, e^(scale(s - max)) = 2^(s*k - max*k) in one
  FMA, 2^f by a cubic (relative error 1.8e-4) + scalef: 1.505 -> 1.417 s.
- K tiles by 16x16 transposes (bit-identical): 1.404 -> 1.382 s.
- Residual add folded into the layernorm call (bit-identical; the plain
  loop was scalar): 1.358 -> 1.327 s.
- Not kept: GELU divide as rcp14 + Newton (-2.8%, superseded by the
  polynomial); row chunks of 2/8/16/32/64 blocks in mm_tiles instead of
  4 (noise, no clear winner).
Bench (alternated): embed_docs_minilm 5.38 -> 4.65 s; stage7 cosines
unchanged (worst 0.99997).


## embed: softmax without the largest score (speed step, 2026-12-22 15:50-16:00 UTC)
Phases of tile attention (12 heads, 128 tokens, k TSC cycles; the other
products of a layer 441): keys and values 42, queries turned 16, K x Q' 34,
softmax 88, P x V 15-45, result turned back 29. The softmax took the
largest score off first, so that e^x cannot overflow. Now it runs without
(scores are small numbers in practice), and only if a query's sum is not
between 2^-80 and 2^80 again with it; 2^f by a quadratic (1.8e-3, as fine
as bf16) instead of a cubic; two sums side by side: 88 -> 45. On random
input P x V fell from 45 to 15 too: the clamp at 2^-126 had made
denormals. 400 texts of 100 words, alternating: 2 threads 0.597 -> 0.570 s
(15 runs), 1 thread 1.125 -> 1.007 s (9 runs); worst cosine 0.9974 ->
0.9978. Prefetching the rows a transpose reads next: no gain.

## embed: bert_int8, the 8-bit products without AMX (2026-12-22 15:05-15:30 UTC)
Why: a scratch build that hides instruction sets from the engine
(`-include` of a header that redefines `__builtin_cpu_supports`; levels
AVX2, AVX-512 with VNNI, with bf16) ran the quick benchmarks within a
factor of 1-2 of the full processor everywhere but in the text model:
embed_docs_minilm 0.27 s with AMX, 3.3 with bf16, 6.3-7.1 without;
embed_query 1 -> 3-8 ms. The scoring machine may have no AMX.
What: mat8.h has the packed weights (4 inputs of 16 outputs per 64-byte
line, what TDPBUSD, VPDPBUSD, VPMADDUBSW and SDOT all read), the cutting
off of large inputs and the sums as before; the kernels differ:
- AVX-512 VNNI: 12 rows x 32 outputs in registers, inputs 128 higher
  (unsigned) with the weights' sums taken off: 131-157 multiply-adds per
  TSC cycle (tiles 280-550), whatever the size.
- AVX-VNNI: 6 rows x 16 outputs, 63-96. AVX2: the same with
  vpmaddubsw + vpmaddwd + vpaddd, 38-48 (f32: ~10).
- vpmaddubsw adds two products in 16 bits: with inputs of 0 ... 255 the
  usual way out is weights of 7 bits (-63 ... 63): worst cosine 0.9927
  (average 0.9987), too near the limit of 0.99. The overflow needs two
  large weights next to each other; scaling an output so that no pair
  (0-1, 2-3 ...) adds up to more than 128 costs nearly nothing, as the
  largest weights are few: 0.9969 (average 0.9995), like 8 bits.
- NEON: 4 rows x 16 outputs with SDOT by lane, inputs flipped to signed
  ones; clang's code for it has no spills (160 sdot for 1-4 rows); not
  measured (no such machine).
- Attention: f32, K x Q' with 32 queries as columns, softmax down the
  columns, then P x V: 24 multiply-adds per cycle (AVX-512), a quarter of
  the time of a long text.
- GELU without vpermi2ps: x * Phi(x) with a polynomial of 5 terms in x^2
  on |x| <= 3.2, an eighth of an 8-bit step off (tools/fit_gelu.py phi).
Strengths: 3.5-8 times faster than f32 on processors without AMX, a
quarter of the memory. Weaknesses: as bert_amx8's.
Next: scores in 16-bit integers (vpdpwssd: twice the products of f32).

## embed: bert_amx8, 8 bits with the large numbers cut off (2026-12-21)
Idea: TDPBSSD makes twice as many products per instruction as TDPBF16PS on
half the bytes, and a short query's time is reading the
weights (22 MB of bf16, 10.6 MB of int8). bert_amx_int8 (2026-12-19) had
been dropped for accuracy: worst cosine 0.9900. Simulated in numpy on 58
texts (cosine to f32, minimum / average):
- everything int8, a scale per row that covers the largest input: 0.9900 /
  0.9970. The loss comes from a few inputs per row that are 20–60 times
  the mean size, nearly always the same (dimensions 99, 223, 63 …, one
  GELU neuron per layer): the other numbers get 2–4 bits.
- cut off at 8 × the row's mean size, the rest multiplied apart: 0.9982 /
  0.9994, about 0.6 numbers per row (first feed-forward product 1.2).
- GELU'd inputs at a fixed scale, 0 … 255 for −0.17 … 3: as good as exact
  ones (0.9980 / 0.9992 against 0.9983 / 0.9994 with exact inputs of that
  product); one scale means the product before can write them directly.
What it took, each measured (600 texts of 100 words in one INSERT, best of
9–15 alternating runs, whole process; bert_amx 1.70 s):
- int8 tiles, cut-off numbers multiplied in f32 as they came: 1.30 s.
- GELU'd rows straight into bytes; cut-off numbers as 16-bit factors of the
  row's scale added to the tiles' integer sums (exact, so the order does
  not matter and a text's vector is the same alone and in any batch), up
  to four "hot" inputs for all rows as pairs (vpdpwssd): 1.20 s.
- Φ as 31 straight pieces read with vpermi2ps instead of a degree-17
  polynomial for erf, layernorm in AVX-512 floats, pooling row by row:
  1.09 s. A loop of its own for each case (hot pairs, GELU or not) with
  the few other cut-off numbers added before it: the write-back of 16
  numbers 13.4 → 6–8 cycles with GELU, 6.6 → 4 without.
- Attention with the queries as columns: K·Qᵀ gives a row of scores per
  key, so maxima, exponentials and sums run down 16 queries at once (no
  adding up across a register, no masks), the exponentials of two keys
  are a tile row of the product with V as they are, and the division by
  the sum happens in the result. About a third less time.
- Rows in groups: a batch of 512 rows went through each product as a
  whole, 4–5 matrices of 0.8 MB: more than the second-level cache. Now
  whole texts up to 128 rows for attention, 64 rows for the feed-forward
  part: 1.11 → 1.04 s.
- Sums in four registers side by side (layernorm, input scales; gcc -O2
  does not unroll them): 7.4 → 4.4 cycles per 16 inputs. In all 0.93 s.
- The tiles alone make 1230 products per cycle, 1020 with loads from the
  first-level cache, 770 from the second, 200 from the third (12.5 bytes
  per cycle and core, whatever the pattern or prefetching). So: short
  texts read their weights on both cores (outputs shared), 0.45 ms, of
  which 0.25 are the 10.6 MB; long ones share by rows, because the cores
  pass each other rows more slowly than they read weights again: 128
  tokens 3.7 ms on one thread, 3.0 shared by outputs, 2.05 by rows.
- Weights in 2 MB pages, matrices one behind the other: no change in
  batches, first embed() of a process 14 → 11 ms.
- No gain: rows of X laid out as tiles instead of by row; prefetching.
Accuracy (stage 7: at least 0.99, average 0.995): worst 0.9974, average
0.9996; tools/bertref.py (random text) worst 0.9979. For models that are
deeper or have a few weights far above the rest, the rounding is estimated
at load (bert8_exact_enough) and the model runs in bf16 if it is three
times minilm's; checked with a copy of minilm with one column × 200.
Results (2 cores Xeon 2.10 GHz, medians of 3–5 alternated): see the table.
Strengths: twice as fast as bf16 with half the memory. Weaknesses: a pair's
similarity moves by up to 0.003; AMX-INT8 processors only.
Decision: default; bert_amx stays (closer to f32, and the fallback).


## server: who waits for the disk (2026-12-21)
8 clients that insert in a closed loop, 2 cores (they need one of them), a
sync of 32–60 µs. strace: 3.6 futex calls per commit, 4 rows per sync.
- Waiting for a full group before writing (as many commits as took part in
  the last flush or came during it, for at most one flush time; no wait
  for a client alone): groups 3.7 → 5.8, but 17k → 14k commits/s: what a
  flush costs is not much more than what the waiting costs, and while a
  flush runs the next statements are worked on anyway. Dropped. (Worth
  another try where a sync takes milliseconds: there the two halves of the
  clients would take turns, too.) sched_yield before a flush: no change.
- Answers in the hub's hands (kept): a session whose commit has to wait
  hands its answer over and reads the next request; the hub's thread
  writes what has come and sends the answers. 28,800 → 2,750 futex calls
  for 8000 commits; server_commit_8 0.150 → 0.129 s, 15.9k → 18.4k
  commits/s, 2.5 → 3.0 times one client (medians of 9). A lost commit's
  answer becomes the error there (tools/probe_server_full.py). What is
  left in the server: read 20%, send 14%, fdatasync 15% of its time.


## text_index: the index in the file (2026-12-21)
A process that asks one keyword question read the whole table and
tokenized it: 0.55 s for 200,000 documents. The vector index had been
stored in the file already. Choices:
- Not the arrays in memory as they are (32 MB, and the pair index, for a
  17 MB table): varints per word, 10.5 MB; decoding 60,000 postings takes
  0.2 ms, and only the query's words are read.
- Places of the words in their rows are stored, too (a third of it): with
  them, phrases, NEAR, ^ and column filters need no row of the table.
  Rows are built from them as the forward index would give them, with
  "another word" where no word of the query stands.
- What changed since is found as for the other indexes, by the births of
  the table's pages. bm25 needs exact counts of rows, words and rows per
  word: the runs of unchanged rows between the rewritten leaves say which
  rows of the index still exist (all others are dead), the rows of the
  rewritten leaves are tokenized into an index of their own.
- The code that answers queries in memory runs on this index unchanged; so
  the scores are the same bits (tools/probe_fts_change.py --file, 60,000
  statements against method scan, 0 differ).
- `count(*)` and lists of rowids do not read the rows at all: 55,000
  matches 10 ms.
Cost: writing the index 0.12 s once (after 0.1 s without input or at the
end of the run), the file grows from 21 to 32 MB. A statement that came
while index data was written had to wait (hybrid 0.064 → 0.084 s: the
benchmark's pauses fell into it; 0.28 s for an index of 1M vectors): now
input is looked for once per MB, and writing given up when some is there
(at most 5 ms).


## sql_text: the INSERT load path (2026-12-20)
Callgrind on 200k rows (`INSERT INTO big VALUES (1, 1, 1131.28..., 'n31'),
...`, 1000 rows per statement), instructions before -> after each step,
load_rows (1M rows) medians of 3 alternated with the previous commit:
- Rows of plain literals (number, -number, 'text', X'..', NULL, TRUE,
  FALSE followed by `,`/`)`) parsed straight to values, no 472-byte
  zeroed Expr nodes (speculative, parser restored otherwise): 1.681G ->
  1.487G; load_rows 0.950 -> 0.797 s.
- parse_double: decimal -> double exact with 128-bit integers when the
  significand has <= 19 digits and |exp10| <= 19 (product, or quotient
  with sticky bit, rounded once by the u64 -> double conversion); strtod
  only for the rest. glibc strtod cost ~1000 instructions per call.
  unittests/test_numparse bit-compares 2.4M strings (random, halfway,
  edges) with strtod. Also used for vector text: 1.487G -> 1.329G;
  load_rows 0.835 -> 0.702 s; vec_index_insert 0.059 -> 0.052 s.
- enc_value with one reserve per value, decimal integer literals <= 18
  digits without overflow checks, TK_FLOAT tokens straight to
  parse_double, the literal row buffer reused: 1.329G -> 1.125G; load_rows
  0.872 -> 0.702 s.
- Lexer with a 256-byte class table, positions in locals, and an inline
  path for `( ) , ;` after at most one space: 1.125G -> 1.053G; load_rows
  0.716 -> 0.606 s. A differential harness (old vs new lexer on 300k
  mutated windows of the test files, 5.9M tokens) found no difference.
  A noinline slow path was no better (1.056G).
- Not kept (2026-12-20): integers printed two digits per division
  (index_lookup 20.5k -> 20.0k instructions per query, -2.5%: below the
  5% bar; with _FORTIFY_SOURCE a memcpy of a variable tail became a
  __memcpy_chk call that ate the gain until replaced by byte stores).
- Left: lexer 16% (per-call overhead ~25 instructions), reader 5%, malloc
  per row in row_new and make_cell (2 per row, ~10%).

## embed: recent results (2026-12-20)
Idea: embed() is a pure function of (model, prompted text), so a text
seen recently is copied instead of computed. Per model two generations
of at most 512 texts (hash maps text -> vector): a hit in the old one
moves to the new one; a full new one replaces the old one (approximate
LRU at O(1)). Texts over 8 KB are not kept; INSERT batches still use
the per-statement prefetch (their vectors are not added).
Why now: the fuzzer's 30 s timeout on a mutated stage-7 test,
`SELECT vec_dims(embed(s)), vec_distance_cosine(embed(s), embed((SELECT s
FROM w WHERE i = 300))) FROM w` over 400 rows (texts of 1-400 words):
the uncorrelated subquery's text was embedded on every row and embed(s)
twice per row. Fast build 13.3 -> 3.7 s, checking build 34 -> 10.9 s.
Bench (3 alternations, medians): hybrid 0.309 -> 0.270 s. Honestly: the
bench embeds every hybrid query text in an untimed step just before the
timed queries, so the timed embed() is a hit; without the repeat the
gain is 0. embed_query and embed_docs_potion unchanged (0.001 s; 0.037
-> 0.031 s, noise). unittests/sql/embed_recent.sql: hits, evictions and
recomputation give identical vectors.
Also seen: with another process busy on one of the 2 cores, a single
minilm embed() goes from ~1 ms to ~8 ms (the split products wait for a
descheduled helper). Idea: fall back to one thread when the helper is
late (or measure the load).

## embed: batched embed() in UPDATE SET and INSERT VALUES (2026-12-20)
Idea: the per-statement prefetch (all texts of a statement as whole
forward passes on both cores) served only generated columns; embed()
written in `UPDATE ... SET v = embed(body)` or in each `INSERT ... VALUES
(..., embed('...'))` row ran one text at a time (products split over the
2 cores: ~2.5x slower per text than whole-text batches). EmbedBatch
(constraint.c) gathers the texts of the embed() calls of any expression
over the rows (grouped by model, up to 4), then one embed_prefetch per
model; the calls evaluated afterwards copy the vectors. INSERT VALUES now
binds every row before running any (as SQLite: a later row's unknown
function is reported before an earlier row's integer overflow).
Results (200 texts of 100 words, 2 alternations): UPDATE SET v =
embed(body) 0.88 -> 0.45 s; INSERT VALUES (body, embed(body)) x 100 per
statement 0.95 -> 0.53 s; generated column path (embed_docs shape)
unchanged 0.53-0.57 s. Vectors identical to embed() of one text
(unittests/sql/embed_batch_dml.sql). Not done: INSERT ... SELECT and
SELECT lists (rows stream; they would need a batching sink).

## vector_index: ivf query costs (2026-12-20)
rdtsc per phase of ivf_search, 100 queries x 5 over 200k x 384 (ivf,
894 lists), kcycles per query at the start: centroids 100-130, sorting
the lists' bounds 180-220 (qsort of ~900 Orders, comparator calls),
far-query check 12-17, member loop 400-550 (669 members: int8 bound per
member, ~100 exact distances), total ~750.
- Lists from a min-heap (heapify, pop the nearest bound): sort phase
  -> ~19k; vec_index_query medians of 3 0.042 -> 0.032 s, filter50 0.028
  -> 0.017 s. annulus_rows counts unsorted lists (skip, not stop).
- Member loop: the entry index is the row position (ent[e].pos == e),
  so the bound reads no IvfEntry (a 4.8 MB array: a miss per member);
  all 6 code lines + scale/error/sum prefetched 8 members ahead (only
  the first line 4 ahead before): vec_index_query medians of 5 0.031 ->
  0.029 s, filter50 0.018 -> 0.016 s. Prefetch distance 4/8/16 alone:
  noise.
- Centroid pass in bf16 (AVX-512 BF16 vdpbf16ps, 4 centroids at a time;
  686 KB instead of 1.37 MB): q.c within |q - q~||c| + |q~||c - c~| +
  f32 rounding of q~.c~, so each list gets [dlo, dhi] for the query's
  distance to its centroid; bounds and annuli use the safe side. Phase
  ~70-77k -> ~40-54k cycles (still L3-bound: the member loop evicts the
  centroids from L2); vec_index_query medians of 5 0.033 -> 0.029 s,
  filter50 unchanged; probe_vec_index seeds 1-9: 0 differ (a few far
  queries now go to the scan instead). MINIDB_IVF_F32_CENTROIDS=1: f32.
- Exact distances: ~91 rows per query passed their int8 bound and each
  cost ~2.6k cycles (entry, row header and 1.5 KB vector read one after
  another from DRAM), 235k of the loop's ~420k cycles. Rows that pass
  now wait in a batch of 4: entries prefetched when queued, then all
  row headers, then all vectors, then the distances (h[0] lags by at
  most 3 rows: still a valid bound). In-process 100 queries: batch 1
  ~220-250, 4 ~165-180, 8 ~175-205 us per query. Bench, 4 alternations,
  medians: vec_index_query 0.0355 -> 0.0225 s, filter50 0.0165 ->
  0.0115 s, filter1 0.0275 -> 0.021 s, hybrid 0.303 -> 0.271 s.
- Left: the bound loop (~185k cycles for ~660 members: scattered int8
  codes; list-ordered copies of the codes would make it sequential at
  2x the int8 memory).
SELECT (2026-12-20, later): a SELECT whose result or ORDER BY calls embed()
with a row-dependent text queues its rows (64 at a time; table rows by
pointer, join rows copied), computes their texts together, then runs
each row as before (streaming rows and the buffered ORDER BY/DISTINCT
path, so INSERT ... SELECT too); the batch's vectors are dropped from the
prefetch store after it (a long SELECT keeps no more than 64). Constant
texts are left out (cached per statement). INSERT INTO e SELECT id,
embed(body) FROM d, 200 texts: 1.01-1.25 -> 0.51-0.68 s; vector, hybrid
and keyword benches within noise; unittests/sql/embed_batch_select.sql
(same output as before the change).

## access path: exact index ranges (2026-12-20)
A one-term range WHERE (BETWEEN or one comparison) on an indexed column
with numeric affinity and number bounds is no longer evaluated per row:
index order puts NULL first, then numbers (compared as the term compares
them), then text and blobs, which the term finds greater than any number,
so the slice is exactly the term's rows. Without a lower bound the slice
starts with the NULLs (never true): those ranges keep the test (the first
version missed this; probe_range found 32 differences). Rowid ranges are
exact either way. Range aggregates (`count(*), sum(grp) WHERE val BETWEEN
a AND a+5`, ~3600 rows) in-process 330-380 -> ~220 us; bench range medians
of 3 0.192 -> 0.117 s. unittests/sql/range_exact.sql = sqlite3.
Equality (same day): `WHERE indexed_col = constant` alone (key not NULL)
skips the test too (index_term converts the key as the comparison would,
so the rows equal to it are exactly the term's): index_lookup 20.8k ->
17.1k instructions per query (callgrind, 4000 lookups), bench medians of 3
0.596 -> 0.567 s (Python and output dominate); unittests/sql/eq_exact.sql
= sqlite3.
Not kept: the same for `rowid = integer` alone (pk_lookup 11.6k -> 11.3k
instructions per query, -2.6%: below the bar).

## storage_commit: runs of pages in the meta (2026-12-20, not kept)
Idea: commits writing more than 337 pages (the meta's per-page list)
synced twice; listing runs of consecutive pages (first, count, combined
checksum; 253 runs, at most 4096 pages so that opening checks <= 16 MB)
would keep one sync for 1000-vector inserts (~400 pages). Built (format
2 metas, version 1 still read, a per-page index for the list, unit test
for a damaged page inside a run, tools/probe_crash_big.py 32 kill rounds
0 problems), then measured: the second sync of a big commit only writes
the meta page (strace: data sync ~1.5-2.0 ms, meta sync ~0.06 ms), so 10
x 1000-vector inserts went 49.2 -> 48.2 ms (medians of 3): not kept. The
real cost there was 375 read() calls of 4 KB per read_vectors() file
(fixed: own 1 MB stdio buffer).
Also not kept (same day): commit's snapshot taking the old snapshot's
pointer array (copying only rows past the unchanged prefix) and memcmp
blocks for the prefix: -16% instructions per 1000-vector insert (10.5M ->
8.9M) but wall time unchanged (medians 51.0 vs 52.5 ms: fsync and memory
traffic dominate).

## executor: GROUP BY per-row cost (2026-12-20)
`SELECT grp % m, count(*), sum(val), min(name) FROM big GROUP BY grp % m`
costs ~980 instructions per row (callgrind): eval_expr ~260, agg_step
165, select_grouped 152, agg_add 112, scan_next 70, op_binary 69. An
integer fast path in eval_expr for + - * / % (no op_binary, overflow to
op_binary): 981 -> 861 instructions per row (-12%); bench group_by
medians of 3 unchanged (0.263 vs 0.263 s, too noisy), but in-process (3
queries x 5 per process, 3 alternations) medians 77.7/60.0/88.7 ->
54.2/52.8/73.0 ms per query: KEPT after all (the commit after the
"not kept" one). Next try: read grp/val from the colcache copies
(sequential) instead of the rows when the query only reads numeric
columns, or rows packed contiguously.


## aggregate: slice aggregates from column copies (2026-12-20, kept)
`SELECT count(*), sum(grp) FROM big WHERE val BETWEEN a AND a + 5` (the
bench's range aggregates: ~3500 rows of 1M per query through the val
index) spent ~110 ns per row fetching scattered Row blocks (row pointer,
then the block) and evaluating the argument. aggscan.c: when the scan is
an exact index or rowid slice (or a whole table without WHERE), plain
count/sum/total/avg/min/max of columns read the filter_scan copies
(kind byte + 8 bytes per row, row order) at the listed positions with a
prefetch 16 ahead; integer inputs step inline (count, exact integer sum,
min/max against an integer), everything else through agg_step_value
(same code as agg_step). A copy that is stale is synced only on the
second call that wants it at the same table version (as column indexes),
so tables changed between lookups never pay a full sync. In-process 500
range aggregates (tools/sql_parts.py, 5 rounds, alternated): 109.9 ->
52.6 ms (generic steps) -> 26.5 ms (inline integer steps + prefetch);
full bench range 0.178/0.182 -> 0.056/0.054 s; group_by and join3
unchanged. Next: copies in index order (contiguous slices, ~1 ns per
row) if range aggregates matter more; GROUP BY could read the copies too.

## vector_scan: the far-query pass is memory-bound (2026-12-20, measured)
Hybrid's vector part (30 embedded real-text queries over the synthetic
200k vectors, top 50, the ivf index detects them as far and scans):
phase timers in vecscan.c (temporary build): ivf attempt 0.28 ms, WHERE
positions 0.36 ms, candidate pass 9.3 ms, exact distances of the ~200
survivors 0.16 ms per query. The 4-bit pass tests only the first 16k
rows (it pauses when blocks keep > 1/4), int8 bounds read the rest and
keep ~200 of 200k. A standalone kernel (same VNNI dot + bound math, 2
threads) took 4.4-7 ms on the same machine that hour (12 GB/s; it ran
2.5 ms in a faster phase): the pass is near the bandwidth, so only fewer
bytes per row help (residual 4-bit codes, Ideas). 64-byte-aligned codes
vs malloc's 16: ~5% in the kernel alone, within noise; not tried in
minidb.

## vector_scan: filter1 phases (2026-12-20, two changes not kept)
`WHERE cat = 7 ORDER BY vec_distance_cosine(emb, const) LIMIT 10` on
the bench's 200k rows (index skipped: index_pays samples ~1% kept):
per query (phase timers, tools/vec_parts.py) ~30 us before the scan
(query vector literal, index_pays), ~100 us for the column-copy filter
over 200k cat values (1.6 MB of int64: bandwidth), ~85-135 us for the
int8 bounds of the 2000 scattered rows (keeps ~19), ~10 us exact
distances. Tried: (1) prefetching every line of the next scattered
int8 row (plus its scale/error/sum) instead of only its first line;
(2) the integer filter loop on AVX-512 (8 compares, positions
compressed in a register): phase 101 -> 83 us. Neither moved the whole
query beyond noise in alternated runs (9 rounds, both orders: 17.9 vs
19.7 ms, 20.7 vs 18.9 ms per 50 queries). Not kept. Narrower copies
(int32/int16 per block) or an automatic index for a repeated equality
filter would cut the filter's bytes; the int8 pass on 2000 scattered
rows is latency-bound (a 4-bit pass first, with the cut set by the
first k rows, would read half the lines).

## join: finger search for ascending index lookups (2026-12-20, not kept)
join3 (big rowid range → cats by rowid → tags by index on big_id, 2001
outer rows per query) costs ~3.8M instructions per query (callgrind),
~1900 per outer row spread over the join machinery: eval_quiet (join
keys) 308, eval_expr 240, scan_next 216, access_level_start/next 250,
colidx_equal 105, rowid_bound 78, usable 70, op_binary/value_compare
130, colidx_rowid_span/ordered 100. Tried: colidx_equal starting from
the last lower bound and galloping forward when the entry before it is
below the key (keys come in ascending order here): in-process join3
(tools/sql_parts.py, 7 rounds, both orders) 28.6 → 25.5 and 29.8 → 34.8
ms per 100 queries: no gain beyond noise (the binary search's top
levels stay cached). Not kept. A real gain needs fewer instructions per
outer row (keys read without the evaluator, lookups in batches).

## vector_index: ivf list-ordered code copies (2026-12-20, kept)
The ivf member loop read each member's int8 codes from the column copy
by row position (members are scattered: ~185k of a query's ~450k
cycles, "ivf query costs"). Each IvfList now keeps its members' codes
and numbers (scale, error, code sum, |x|² for l2) in member order,
copied at CREATE VECTOR INDEX (lists split over the cores: the gather is
latency-bound) and re-copied for a list whose members changed when a
query next reads it (cok flag; codes depend only on a row's vector, so
renumbered rows need no copy). Lazy copies alone: few lists repeat in
100 queries, so the bench saw little; eager at build: in-process
(tools/vec_parts.py, 7 rounds, both orders) index 28.6/23.3 -> 18.8/18.3
ms per 100 queries, filter50 15.0/12.65 -> 12.0/13.4; bench over 6
alternations vec_index_query ~0.021 -> ~0.018 s, filter50 within noise,
vec_index_build 0.221 -> 0.237 s (+7%; one thread was +20%), memory +77
MB per 200k x 384. Next: the ~90 rows per query that pass the int8
bound and read their f32 vector (tighter bounds would read fewer).

## vector_scan: 4-bit first for small filtered sets (2026-12-20, not kept)
vec_filter1's 2000 scattered rows (k = 10): a two-pass candidate step
(4-bit bounds of all rows, cut at their 10th smallest upper bound, then
int8 bounds of the rows that reach it) kept 1839 of 2000 rows after the
4-bit pass: with a 1% filter only ~6 rows are near the query, so the
10th nearest is already in the far crowd and the 4-bit error (~0.1)
keeps nearly everything. Reading 3 + 6 lines for 92% of the rows cannot
beat 6 lines for all; timings were within noise. Not kept. (The byte
copy of the filter column, kept the same hour, made filter1 -26%.)

## vector_index: ivf exact distances deferred and nearest-bound first (2026-12-20, not kept)
Without a WHERE, members went into a list of (int8 lower bound, entry)
while a heap of the k smallest int8 upper bounds pruned members and
lists; at the end, exact distances in ascending lower-bound order until
the next bound passes the k-th exact distance. Exact f32 reads per query
93 -> 52 (the int8 bounds are about as wide as the gap between the 10th
and ~50th nearest, so tighter codes would be needed to go lower), but
every member now gets a bound (before: only once the top was full) and
the list is sorted: in-process index 100 queries, 15 rounds, both orders
19.65 -> 19.58 and 20.98 -> 24.66 ms. Not kept.

## vector_scan: 4-bit pass 16 rows at a time (2026-12-20, kept)
Idea: the 4-bit candidate pass reduced each row's 16 int32 lanes with a
lane-crossing reduction (2 widenings + reduce_add_epi64) and computed
its bound in scalar doubles. Now 16 rows' lane vectors are summed by
one transposed reduction (15 adds + shuffles for 16 rows), their lower
bounds are computed 8 at a time in AVX-512 doubles (the same
operations in the same order as bound_axn, rounded to float, gathers
for inv4/err4/norm2) and survivors are written with a compress store.
Results (2 cores Xeon @ 2.30GHz, 504 MB L3: the 38 MB 4-bit copy of
200k × 384 sits in L3): a standalone kernel with 40% survivors was 1.9x
faster (mispredicted branches inflated the scalar version); in minidb
(2% survivors) the 4-bit phase per thread 1.09-1.24 vs 1.24-1.65 ms
(temporary timers, 3 alternations); tools/vec_parts.py exact, 9 rounds
each order, medians: 35.7 -> 30.3 ms and 23.0 -> 21.9 ms per 10
queries (both orders faster, 5-15%; the machine's level moved between
the two runs). Plans and results identical to before (4-bit/int8
survivor counts for cosine and l2, also in the checking build).
Decision: kept. The pass is now ~26 cycles per 192-byte row per thread,
close to what L3 delivers per core: fewer bytes per row (residual or
2-bit codes) are the next step.

## aggregate: GROUP BY from column copies (2026-12-20, kept)
Idea: `GROUP BY col | col % c | col / c` (c > 0 an integer literal)
over one table without a WHERE left to test, with plain aggregates
(count/sum/total/avg/min/max of a column, count(*)), read from the
column copies instead of the rows (aggscan.c group_scan_copies): pass 1
computes every row's group (a direct table for col % c ≤ 65536, else
open addressing; x % c by a multiply with 1/c and one correction when
|x| < 2^52; unittests/test_modrecip: 15M values vs %), then one specialised
loop per aggregate (kind and listed/unlisted rows as constants). Text
columns now get copies too: kind 4 with the first 8 bytes big-endian in
iv, so min/max of text compare prefixes and read the row only on a tie
(the best's prefix kept per group). The copies of all columns a query
wants are asked for together, so the second such query builds them all.
Results (2 cores Xeon @ 2.30GHz; tools/sql_parts.py, 1M rows, medians of
5, both orders): group_by 229.7 -> 88.6 ms and 179.2 -> 75.8 ms (5
queries `grp % m, count(*), sum(val), min(name)`); callgrind per row
~420 -> ~130 instructions; the rest within noise. Steps: row-wise first
(161 -> 110 ms per 5 queries, scratch timing), text prefixes and
column-wise passes (-> 77), reciprocal modulo (-> 65).
Lesson: an inline prefetch helper that GCC did not inline into
agg_scan_copies left that loop without prefetches (range_agg 33 -> 63
ms, invisible in callgrind); always_inline restored it.
Follow-up (same day): a query over the whole table builds all the copies
it wants at once, in one pass over the rows (colcache_views; was: one
query refused, the next built each column in its own pass): the bench's
5 group_by queries in a fresh process 170 -> 113 ms (first query 31 +
75 -> 37-55 ms), before the GROUP BY change 218 ms.
Follow-up 2: a WHERE made only of `col op number` terms (the scan's
column-copy filter) gives the row positions straight from the copies
(unless a value there is not a number): 1M rows, 5 queries each, in one
process: `GROUP BY grp % 7 … WHERE grp < k` 105.2 -> 35.4 ms, `count(*),
sum(val), max(name) … WHERE grp >= k` 116.4 -> 41.7 ms; the bench's
group_by/range_agg within noise.
Follow-up 3: GROUP BY a text column (every value text): groups by a
hash of the bytes with a byte compare (the row's value read for each
row): 1M rows, 3 queries with 100k groups each 498 -> 385 ms (sorting
and finishing 100k groups is the rest).
Follow-up 4: two integer keys (`GROUP BY grp % m, id % 3`): open
addressing on the pair: 1M rows, 5 queries 317.9 -> 51.6 ms. (Seen on
the way, both paths alike: with a key expression that is an int in some
rows and an equal real in others, SQLite's group representative can
have the other type: `GROUP BY a % 4, g` with min(h); left alone.)
Decision: kept (default with filter_scan columns; MINIDB_FILTER_SCAN=rows
is the general path). tools/probe_colagg.py now also runs GROUP BY
queries twice each (default vs rows path identical; vs sqlite3 only
known scan-order differences: group_concat order under SQLite's covering
index scans, ties of ORDER BY count DESC when SQLite groups by a sorter
after a rowid range).

## output: answers in batches (2026-12-20, not kept)
Idea: leave answer lines in a stdout buffer while more statements are
already read, flush before the reader waits for input (one write per
buffer instead of per statement). tools/sql_parts.py, 5000 lookups,
medians of 5: with a 64 KB buffer pk_lookup 16.4 -> 23.2 ms (slower: the
harness parses lines while minidb works; batches leave a serial tail of
parsing at the end), with 4 KB 19.3 -> 20.6 ms; index_lookup within
noise. Also a crash would lose answers of committed statements still in
the buffer. Not kept.

## vector_index: where the ivf build goes (2026-12-20)
CREATE VECTOR INDEX on 200k x 384 (cosine), temporary timers: sample 8
ms, 5 Lloyd rounds on 14.3k sample rows 50-60 ms, assigning all rows
107-147 ms (per thread: gathering the row vectors 38-47 ms, AMX argmax
over 894 centroids 67-82 ms, exact distance to the chosen centroid
10-16 ms), sorting the lists 14 ms, list code copies 20-25 ms.
- Kept: prefetching the vector two rows ahead while gathering (gather
  38-47 -> 27.5 ms per thread): CREATE VECTOR INDEX medians of 7 in one
  process each, both orders, 218.2 -> 208.7 and 215.8 -> 200.9 ms (a
  borderline 4-7%; an earlier try that prefetched the Row, not its
  vector lines, gained nothing: "ivf build time" above).
- Tried: AMX_ROWS 128/256 instead of 64 (no change: argmax_tiles walks
  the centroid tiles once per 4 row blocks whatever T is).
- Tried, not kept: argmax_tiles with 16 row blocks per pass over the
  centroid tiles (CHUNK 4 -> 16, AMX_ROWS 64 -> 256): medians of 7, both
  orders, 233.6 -> 238.9 and 202.9 -> 204.5 ms (no gain: streaming the
  centroids from L2 is not the limit).
- Tried, not kept: 3 Lloyd rounds instead of 5: build medians of 5
  201.5 -> 180.0 ms, but vec_parts index 18.3 -> 21.7 ms and filter1
  15.0 -> 17.8 ms (worse clusters prune less).
- Idea: a cheaper argmax fold (tile stores + compare per 16x16).

## sql_text: VALUES rows read straight from the text (2026-12-20, kept)
Idea: a row of plain literals `( v, v, … )` is read byte by byte
(parse_literal_row: integers of up to 18 digits accumulated while
scanning, reals by the lexer's number rule + parse_double, strings,
NULL/TRUE/FALSE, a minus with spaces) instead of one lexer token and
parser step per literal and comma; anything else (comments, hex,
blobs, expressions, wide rows) goes back to the token path untouched.
Also the statement reader looks for the next special byte 16 at a time
(SSE2) instead of byte by byte.
Results: callgrind, 200k rows in 1000-row INSERTs: 790M -> 598M
instructions (lexer 166M -> 18M, reader 54M -> off the top list);
1M-row load in a fresh process (file, BEGIN/COMMIT), alternated:
0.58-0.61 -> 0.51-0.54 s. tools/insdiff.py (old vs new binary on
random VALUES with edge literals, errors and positions): 30 seeds x 400
statements identical, also in the checking build (which caught a
signed overflow in a first version accumulating 19 digits).
Left: parse_double ~355 instructions per 17-digit real (a 128-bit
division; Eisel-Lemire would avoid it), row_new/malloc per row,
affinity and constraint checks per value.
- Tried (not kept): parse_double with 8 digits at a time (SWAR, as
  fast_float) and a divq instead of the 128-bit division: 71.0M ->
  70.7-72.4M instructions for 200k reals of 16-17 digits (the 8-digit
  tries fail on the short integer parts; the division was not the cost).

## aggregate: index-ordered column copies for slice aggregates (2026-12-20, kept)
Idea: an aggregate over an index range (`count(*), sum(grp) WHERE val
BETWEEN a AND b`) read each row's copy entry at a scattered position
(~3500 random reads per query on 1M rows). Now a column's copy can also
be kept in the order of a column index (colcache_view_ordered: built
from the fresh copy and the index's positions when wanted twice at one
table version, 9 bytes per row per (column, index), freed with the
copy): the slice's entries are contiguous.
Results (tools/sql_parts.py, 1M rows, medians of 7, both orders):
range_agg 24.1 -> 15.2 ms and 19.7 -> 13.4 ms per 500 queries;
range_limit and group_by unchanged. probe_colagg/probe_range 0 differ
(also in the checking build).

## executor: ORDER BY a numeric column LIMIT k from its copy (2026-12-20, kept)
Idea: `ORDER BY col [, …] LIMIT k` on a big table where no index leads
with col read every row into the top-k collector. Now (scan_col_topk,
aggscan.c) the column's copy gives the k-th best value (a heap over 8
bytes per row; integers or reals, NULLs placed as ORDER BY says) and
the scan visits only the rows at least as good, ties all included and
in scan order, so the collector picks exactly what a full scan would
(no tie decision moves); a WHERE of numeric column terms filters on the
copies first. Falls back when ties would bring more than 4k + 1024 rows,
for text/mixed values, k > n/16 or tables under 4096 rows.
Results (1M rows, 5 queries each, one process): `ORDER BY grp DESC, id
LIMIT k` 208.0 -> 26.7 ms, `ORDER BY grp, val DESC LIMIT k OFFSET 3`
179.6 -> 26.1 ms (the first query builds the copy). New
tools/probe_col_topk.py (vs sqlite3 and vs MINIDB_FILTER_SCAN=rows, in
order): 11 seeds x 300 queries, 0 differ, also in the checking build.

## executor: DISTINCT without byte keys (2026-12-20, kept)
Idea: DISTINCT (in aggregates, and SELECT DISTINCT of one column) built
a byte key per value (a StrBuf malloc'd and freed per row for
aggregates) and probed a byte-keyed hash map. Now integers (and reals
holding one: 1 and 1.0 stay one value) go into an integer set and texts
into a set of byte strings it does not copy (their bytes stay in rows or
the statement arena); other values keep the byte keys (the key spaces
never meet). Results (1M rows, one process, 5 rounds medians):
SELECT DISTINCT (3 queries) 126.7 -> 58.1 ms; count(DISTINCT int) (2
queries) 103.4 -> 42.4 ms; count(DISTINCT name) GROUP BY grp % 10 388.9
-> 176.6 ms. Mixed-type DISTINCT check vs sqlite3 (1/1.0/'1'/x'61'/''/
NULL/-0.0/2^53 neighbours, 10 query shapes) identical; probes
aggregates, colagg, difftest, mutdiff 0 differ.

## text_index: one word ranked by a pass over the rows (2026-12-21 21:00 UTC)
Idea: `word NOT other ORDER BY rank LIMIT 10` spent its time in subtracting
postings and in one score per candidate. The bm25 of a single word depends
only on the row's count of the word and on its length, so for every count
there is a longest row that can still beat the k-th best. The postings are
added up in one byte per row (a prefix adds up all its words, NOT sets the
bytes of the other side's rows to 0), and a loop without branches compares
the lengths (FtsIndex.len, 16 bits per row) with the limit of each row's
count: pshufb/vpermb/tbl looks the limit up. Only rows that pass are
scored; the limits shrink in between.
Results (2026-12-21, 2 cores Xeon with AVX-512, tools/ab.py alternating):
full keyword bench 0.035 → 0.016 s (medians 0.045 → 0.018), hybrid as
before. Per kind, 200 statements: NOT 366 → 94 µs, prefix 249 → 79, one
word, AND, OR and phrase the same. Kernels: AVX-512 13.1 ms in total,
AVX2 14.1, plain loop 28-37 (before: 25-34).
Strengths and weaknesses: the cost of the pass is the table (200,000 rows
in 10 µs), not the matches; below 1,000 postings the old way is used, and
also for words that are in a row 255 times or more, column filters, NEAR.
Decision and reason: default; a machine without the kernels loses nothing.

## embed: the first embed() of a process (2026-12-21 21:25 UTC)
A process that answers one question with embed() spent 11 ms in loading
minilm (timeline with clock_gettime in a copy of the code): six layers of
weights (42 MB of f32, mapped from the file) turned into 8-bit tiles on
two threads, 2.5–3.5 ms per layer, and tokenizer.json (30,522 words)
parsed into a tree on a third thread, 5 ms.
- Page faults: a layer read through faults 2.75 ms, after
  MADV_POPULATE_READ of its 6 matrices 0.2 + 1.7 ms (microbenchmark).
- The pass for each row's largest weight: one sum and one maximum in a
  chain, 22 cycles per line from the page cache; 4 of each side by side and
  a prefetch 4 KB ahead: 8–10 cycles (1.3 → 1.1 ms per layer).
- Vocabulary: json_parse_ids reads the "vocab" object into an array of
  (key, length, id) with keys pointing into the text, no node, no copy:
  1.9 ms in all, of which hashing is most.
- Word pieces: the hashes of all beginnings of a word in one pass (FNV goes
  byte by byte), pieces longer than the longest token not tried:
  embed_docs_potion unchanged (0.041 vs 0.043 s).
Results (2 cores Xeon 2.10 GHz, alternating): bench open_embed medians 18
→ 14 ms (best 15 → 13); /tmp timeline: model ready at 7.5–9 ms instead of
10.5–16. What is left: zeroing the 10.6 MB of tiles (2 MB pages, ~1 ms of
CPU), reading 42 MB once, 1 ms for the first forward pass, 1.3 ms to start
and leave the process.
Decision: default (no other way kept: same results, bit for bit).

## vector_index: ivf_rank (exploration 2026-12-22 07:05 UTC, exp/vector_index-rank)
Idea: on the bench's clustered 1M data a query's top 10 lie in one data
cluster of ~3300 rows that no finer partition splits (EXPERIMENTS Ideas),
so r95 cannot read fewer rows than exact; it can trust the codes more.
Prototype counts (scratch build, 210 queries): the true top 10 among the
best R rows by the 1-bit estimate: R=320 for 96% (too weak alone); by the
3-bit estimate: R=20 for 95%, 40 for 99%.
Versions (1M, tools/vq.py in one process, MINIDB_VTIME CPU per search):
1. k-th distance from the codes' upper bounds, exact distances for the
   best 3k by 3-bit estimate: no gain; with a 1% filter 3x slower (it got
   no column-copy filter terms: fixed by accepting ivf_rank there).
2. k-th from estimates: r95 200 vs 216 us (exact 115 -> 30); a heap of
   the best 1-bit estimates to skip refining (R1 = 50k) cost more than it
   saved (234 us): dropped.
3. error bounds scaled by RF: RF 0.7 172 us (recall 0.98), 0.5 140 us
   (0.9625); r99 196 / 161 us (0.9975 / 0.991).
4. RF calibrated per target on rows as queries (bisection over a ladder
   0.3-1.0, goal target + min(0.025, (1 - target) / 2)); recall_probe found
   k=1 filtered groups below target with the ranking cut alone (R = 3k):
   a second pass now gives an exact distance to every ranked row whose
   bound is within the exact k-th, the rank walk runs only calibrated
   (slack < 1) and without a filter, the safe mode is ivf_est's walk.
   probe_recall 120 groups 0 below target (ivf_est 0).
Results (07:30 UTC, 2 cores Xeon 2.1 GHz): A/B of the bench (medians of
3, 50 queries): vec1m_r95 0.019 -> 0.014 s, r99 0.018 -> 0.018, f10/f1/
f01 equal, exact equal, vec1m_build 0.046 -> 0.31 s (calibration: 40
sample truths and 3 bisection sweeps per target, ~155 ms CPU).
Strengths: r95 a quarter faster with the recall the target asks; the
calibration adapts the trust to the data. Weaknesses: build time; r99
gains little on the bench; filtered searches unchanged.
Decision: kept as a method (not default: the build cost, and r95 alone).
What is left of an r95 search: the centroid pass (~45 us), the 1-bit
scan of ~3300 rows (~50 us), ~470 refines: next approach B.

## vector_index: groups for the centroid pass (exploration 2026-12-22, exp/vector_index-groups, dropped)
Idea (B of the plan): an r95 query spends ~55-65k cycles multiplying the
int8 means of all 2000 lists (768 KB; ~22k cycles when hot in a
microbenchmark, so mostly waiting for memory in a real search). Score the
index's ~44 coarse groups first, the lists of the nearest 6 exactly, the
rest from their group. The est arrays need a value for every list.
Results (1M bench data, MINIDB_VTIME, 400 searches each):
- a bound for the rest ((|q - g| - radius)²): the radii of 384-d groups
  are as large as the distances, so far lists look near: searches read
  thousands of rows or fall back to scans (r95 15 ms a query).
- the expected distance (|q - g|² + |m - g|², the cross term averaging
  out): ivf_est r95 200 -> 189 us, ivf_rank 166 -> 157 us, r99 -10%,
  recall equal, probe_recall 0 groups below target. But the bench's
  hybrid search (text embeddings, queries unlike the clusters) 0.037 ->
  0.175 s (6 groups scored exactly) and 0.154 s (12): its estimates of
  the rows to read go wrong for such queries.
- kernel alone: 8 rows at a time with a tree reduction, 22-28k -> 20k
  cycles a pass in a microbenchmark (not tried in place).
Decision: dropped (small gain, a large loss for queries unlike the data).
At 07:47 UTC.

## vector_index: ivf_rank becomes the default, kernels (2026-12-22, exp/vector_index-batch)
- ivf_rank's calibration searched its 40 sample rows exactly without the
  column's int8 bounds (~3 ms each on 1M rows): with them CREATE VECTOR
  INDEX on 1M takes 0.087 s instead of 0.31 (ivf_est 0.045).
- One scale per target whatever k it was measured with (the ranking keeps
  3k + 10 / 5k + 20 rows): the hybrid search's LIMIT 50 had paid a
  calibration at its first query (0.032 -> 0.050 s); now 0.029.
- The 1-bit scan 8 rows at a time (sums by a transpose-add tree, the
  rows' numbers transposed, estimates as vectors with estimate()'s
  operations, survivors by compress-store): 34.4 -> 25.3 cycles a row,
  measured alternating with the row by row kernel call by call in one
  process (the machine's noise of +-15% between processes hides 5%).
  The same for the 8-bit means of the centroid pass: 22-28k -> 20k cycles
  in a microbenchmark, but in a search the pass costs 69k (43k when
  repeated at once): memory, not tried in place.
- Decision (08:09 UTC): ivf_rank is the default (A/B of the bench above;
  probe_recall in memory 120 groups and in files 24 groups, 0 below the
  target; probe_vec_cold 0 differ; all methods pass in both builds).

## vector_index: refine 8 candidates at once (2026-12-22 08:20 UTC, exp/vector_index-refine8, not merged)
Both codes of up to 8 candidates of a list refined together (sums by the
transpose-add tree of the 1-bit scan, numbers transposed, estimates as
vectors), the walks taking their candidates 8 at a time with the same
decisions (identical answers). Interleaved A/B in one process (walks
alternate between the kernels, rdtsc around each walk, 1M bench data):
ivf_est r95 walk 433k -> 420k cycles (-3%), ivf_rank 271k -> 263k
(-2.7%). Below the 5% rule: not merged; the branch has it. The refine is
not where an r95 search waits.

## filtered exact search: column terms before int8 bounds (08:45 UTC, exp/vector_index-exactfilter)
Exact searches (PRAGMA vector_recall = 1) with WHERE cat < 10 took 1.5x
an unfiltered one (0.74 ms on 1M): every member of a list read got its
int8 bound before WHERE was asked, and below 5% kept the filter-first scan
was chosen because the column copies' terms were only made for searches
below target 1. Now the exact walk tests the terms on the copies first
(only members passing get an int8 bound; only they count toward the
"give up and scan" limits), and the index decision uses the copies at
target 1 too. Bench A/B (medians of 3): exact_f10 0.037 -> 0.019 s,
exact_f1 0.037 -> 0.014, exact_f01 0.010 -> 0.008, unfiltered and the
approximate ones equal (noise +-20% in the r95 rows, bests equal).
Identical answers on 400 exact filtered queries; probe_recall,
probe_filter_scan, probe_vec_cold clean. Decision: default.

## exact search: bounds first, nearest bound first, 8 at a time (2026-12-22 09:00 UTC, exp/vector_index-exact2, not merged)
Phase times of an exact search (recall 1, 1M bench data, rdtsc): the bf16
centroid pass 166k cycles, the walk 557k: exact distances 161k (177 rows,
~900 cycles each: entry -> row -> vector), int8 bounds of 3329 members
~120 cycles each. Tried: every member's int8 bound first (8 rows at a
time), then exact distances in the order of the bounds (the k-th is tight
after ~k of them: 51 -> 23 rows within the k-th). Interleaved A/B (one
process, walks alternating): 413k -> 417k cycles unfiltered, 311k -> 287k
with WHERE cat < 10. The walk waits for the 1.3 MB of int8 copies it reads,
not for arithmetic. Not merged (no gain where it matters); the branch has
it. Ideas left for exact: int8 centroids with rigorous error bounds for the
centroid pass (half the bytes of bf16: ~80k cycles), a 4-bit first bound.

## exact search: 8-bit centroids (09:02 UTC, exp/vector_index-cent8)
The exact search's pass over all centroids read the bf16 copy (1.5 MB for
2000 x 384) and waited for it (166k cycles of a ~720k search). The
centroids now also have an 8-bit copy (ivf_bytes, as the est means; built
with the bf16 one, 768 KB) with each one's rounding error computed exactly
at build and the query's at search, so the bounds stay rigorous:
|q.c - q~.c~| <= |q - q~||c| + |q~||c - c~| (+ float scaling slack).
Interleaved A/B in one process (alternating per search): 139k -> 71k
cycles for the pass; the looser bounds read 6.29 lists instead of 6.12
(~+12k cycles of int8 bounds): ~7% of an exact search. Identical answers
(200 exact and 400 exact filtered queries), probe_recall 0 below target,
probe_vec_cold 0 differ. MINIDB_IVF_BF16_CENTROIDS=1 keeps the bf16 pass.

## vector_index: ivf_pq, product quantization with fast-scan (09:16-09:50 UTC, exp/vector_index-pq, dropped)
Idea (D): what is left of an r95 search at 1M (ivf_rank, ~150 us CPU) is
the centroid pass, the 1-bit scan of ~3300 rows (25 cycles a row), the
3-bit refine of ~470 and ~40 exact distances. Product quantization of
the rows' offsets from their list's centroid (16 centroids per piece,
4-bit codes), laid out in blocks of 32 rows and scanned with each piece's
16 byte-sized distances in a register (vpshufb, as FAISS's fast-scan),
would replace the 1-bit scan and the refine; the best R by the PQ
estimate get exact distances. Method ivf_pq: codebooks trained on 32768
offsets (12 k-means rounds a piece), every row coded at CREATE on all
cores; per list read the query's offset gives the tables (AVX-512: 16
centroids a register), the scan sums them in 16-bit lanes (FAISS's
even/odd trick, 4 pieces a 512-bit register), rows below the R-th
estimate so far kept (branchless), the best R exact; lists as ivf_est
reads them, stopping on the k-th estimate.
Results (1M bench data, 2 cores Xeon 2.1 GHz, MINIDB_VTIME, r95):
- 4-dimension pieces (48 B a row): too coarse: recall 0.65 with R = 10k
  + 10, 0.855 with 30k, 0.987 with 100k (1000 exact distances).
- 2-dimension pieces (96 B a row): recall 0.975 with R = 10k + 10 (110
  exact), 0.999 with 30k; all quick tests pass with R 10k.
- CPU per search: 391 us first (scalar tables, widening sums), then
  AVX-512 tables 140k -> 28k cycles a query, scan 146k -> 111k, finally
  240 us vs ivf_rank 147 us in the same tools/vq.py run (wall 363 vs
  201 us). Phases (kcycles a query): centroid pass 55-70, tables 28,
  scan 110-120 (32 when the codes are in cache: memory-bound, 96 B a
  row), candidates 60, exact 113 (110 rows).
- prefetching a list's codes while its tables are made: no gain (the
  stall moves into the prefetches).
- build: 1M rows 3.8 s with ivf_rank, 10.7 s with ivf_pq; +96 MB.
Strengths and weaknesses: a strong estimate per byte for fast-scan, but
at the accuracy the recall needs it reads twice the bytes of the 1-bit
codes for every row; ivf_rank's 1-bit filter plus 3-bit refine on a few
hundred rows reads less.
Decision: dropped (1.6x slower in CPU at r95, a fixed R is no use for
0.99, +7 s build, +96 MB). Branch kept.

## vector_index: one search on two cores (09:55-10:10 UTC, exp/vector_index-par, dropped)
Idea (E): the bench runs one query at a time and the second core idles.
The text models' helper thread (bert_pool.c: spins 100 us after a job,
then sleeps) takes half of the work: the centroid means pass (each core
keeps its half in its L2), and the lists of a walk (two lanes take the
next list in order under a spinlock, each with its own k smallest; the
least lane k-th, shared through an atomic, cuts both and decides
stopping as alone; merged at the end). pool_try_run: a search uses the
helper only when no embed() has it (embed.c takes turns).
Results (1M bench data, interleaved per search in one process, wall
cycles; MINIDB_PAR=2):
- means pass (2000 x 384 int8): shared 104-114k vs alone 53-59k cycles
  with the 100 us spin: the helper is asleep at each search and waking
  it (futex, VM exit) costs more than half the pass. With a 2 ms spin:
  28-33k vs 52-57k.
- rank walk at r95, 2 ms spin: 266-345k vs 309-367k (about -10%); the
  second lane starts with no k-th, so 597 -> 705-850 rows refined, 6.15
  -> 6.4 lists. With the 100 us spin: 0 to +8%.
- exact walk (recall 1, no filter): walk 375-443k vs 394-504k (-5..-12%),
  centroid pass slower when shared, total equal (291 vs 283 us).
- a deadlock found on the way: calibration holds the (recursive) cache
  build lock while it searches; a helper must never take it.
Decision: dropped (no gain with an idle-friendly spin; a helper spinning
2 ms after every search would burn the second core). Found on the way:
the exact search's list ordering (bounds of all 2000 lists, heapify, the
far-query check reading every list's r[k-1]) costs 125-167k cycles of a
~600k-cycle exact search: approach F.

## exact search: order only the lists that can matter (10:12-10:28 UTC, exp/vector_index-xorder, merged)
Idea (F, found while measuring E): before its walk the exact search
(recall 1) computed bounds for all 2000 lists (3 square roots each),
heapified all 2000 (32-byte entries) and, without a filter, looked at
every list's r[k-1] (2000 scattered cache lines) for the upper bound u of
the k-th distance and counted annulus rows over all lists. Measured
(1M bench data, rdtsc, 145 queries): centroid pass 64-84k cycles, bounds
45-49k, heapify 48-55k, far check 56-59k, walk 400-500k.
Change: (1) squared intervals [d2lo, d2hi] for all lists in 8-wide blocks
(the compiler makes vector code) with |c| precomputed (Ivf.cnr); (2) u
from the list with the least d2hi, then only lists with d2hi < u² can
lower it (exact least sum, a handful of lists touched); (3) without a
filter only lists with key <= u (tested as d2lo <= (reach + radius')²,
radii side by side in Ivf.rad, raised with lists' radius by ivf_raise)
go into the order: ~45 of 2000 at 1M; any row of another list is farther
than u >= the final k-th; (4) annuli are counted only when the candidate
lists hold more than a quarter of the rows. With a filter all lists are
still ordered (the k-th passing row may be beyond u).
Results (in-process A/B, alternating per search, 3 runs): ordering
137-169k -> 33-44k cycles (walk unchanged): about -110k cycles (~50 us)
of a ~300 us exact search; filtered (xf.sql) 135k -> 105k. Answers
identical on 1M exact and filtered queries; probe_vec_cold, _vec_index,
_vec_topk, _filter_scan 0 differ; gate ok.
Steps that did not help on the way: the 32 nearest lists by insertion
(46k cycles: too many replacements), argmin with a dependent load (10k).
Decision: merged (no switch: same answers, less work).
Follow-up (10:30-10:35 UTC, exp/vector_index-xorder2, not merged): with
a filter every list is still ordered; walks pop few (400 filtered queries:
131 popped 5-8 lists, 40 popped 9-16, none more). Lists taken in growing
batches (32, 64, ...: the batch's keys by quickselect, a heap of those,
the next batch when it runs out; annuli of the rest counted apart):
ordering 84-96k -> 74-80k cycles (interleaved A/B), the walk's noise
+-15k: 3-4% of a filtered exact search, below the 5% bar for ~60 lines.

## exact search: pipelined row fetch (10:38-10:45 UTC, exp/vector_index-pipe, dropped)
Idea (H): an exact search's ~180 rows that pass their int8 bound cost
~500 cycles each in batches of 4 (entry -> row -> vector, dependent
misses). A 3-stage pipeline (each survivor's entry prefetched when it
joins, its row header at the next survivor, its vector at the one after,
its distance at the one after that; the bound pass between hides the
misses; the pipe stays filled across lists, flushed at the end).
Results (1M, in-process A/B alternating per search, 145 queries x 2):
exact distances 92-96k -> 61-71k cycles, but the walk 445-539k either
way: the int8 bound pass over ~3300 members (~115 cycles each, 1.3 MB)
is the walk; the prefetches only moved the waiting. Answers identical.
Decision: dropped. Next (I): a second reference point per list, so that
fewer members need their int8 bound (a numpy model of 200k rows / 400
lists: members in the annuli 8642 a query -> 4376 with the farthest
member as a second pivot, 3768 with a random one too).

## exact search: a second reference point per list (10:40-10:46 UTC, exp/vector_index-pivot, dropped)
Idea (I): members of the annulus still all get their int8 bound (384 B
each). A second pivot per list (the vector of the farthest member's
codes, made with the list's copy) and each member's distance to it (in a
spare 4 bytes of CopyRow) drop members with |d(q,p) − d(x,p)| − err > k-th
before their bound. A numpy model (200k rows, 400 fresh k-means lists,
final k-th from the start) promised half the members.
Results (1M, the engine's lists, in-process A/B): 3331 -> 3322 members
int8-tested, the walk no faster. Per list (debug): the L2 k-th is 0.52-
0.61, the query 0.37-0.43 from the centroid and ~0.6 from the pivot, the
members 0.6-0.85 from it: |d(q,p) − d(x,p)| stays below the k-th for
all but the pivot. The lists of the query's cluster are big (1490-2787
members, average 500) and its nearest rows are spread through them.
Decision: dropped. The exact walk reads the int8 copies of the query's
whole data cluster; no rigorous bound tried today splits it.

## embed: where a short query's time goes (10:47-10:51 UTC, measured, nothing merged)
A 3-7 word embed() with bert_amx8 takes ~0.55 ms (300 distinct texts:
~185 ms). rdtsc per encode (kcycles, 2 threads / 1 thread): qkv 237-270
/ 320, attention 135-158 / 104, out 139-155 / 124, feed-forward 540-594 /
799, total 1050-1190 / 1355. The weights are 10.6 MB per pass; a plain
read of 8-64 MB runs at ~25 GB/s on one core and ~40 GB/s on two here
(256 MB: 13 / 23), so the pass could take ~265 us (~560k cycles): it
takes twice that. The helper pool: 30 jobs an encode, the helper in
1.3-2.3k cycles after the post, the caller then waits 2-7k cycles a job
for the helper's half (~200k an encode). Attention and the 384x384
output product are slower split than alone. Splitting products into 2,
4, 6 parts a thread: 1095-1129 / 1048-1111 / 1254-1349 / 1290-1296 (2
parts a thread within noise, more parts worse).
4-bit feed-forward weights (simulated: rounded to 16 levels in groups of
32 or 64 inputs, then packed as now; tools/stage7_cos.py): both FFN
matrices worst 0.944 / 0.919 avg 0.988 / 0.984; the first alone worst
0.962 / 0.954; the second alone 0.975 / 0.964 (int8 now: worst 0.9974,
avg 0.9996; SPEC needs 0.99 / 0.995): not usable.
Left (speed steps, see Ideas): attention and the output product on one
thread for short texts, fewer pool jobs per layer.
Tried after (10:55-11:10 UTC, branches exp/embed-short, exp/embed-prefetch,
not merged): (1) a short text's attention (T <= 16) in f32 registers on
one thread (each head's keys sideways, one lane a key; four chains for
the scores): attention 154-164k -> 108-124k cycles an encode, the encode
-1.5..-4% (in-process A/B, alternating encodes), cosines worst 0.99743 ->
0.99776: below the 5% bar. Single-threaded the kernel still takes ~16k
cycles a layer (a query's softmax is a chain of reductions), and with two
threads the Q, K, V halves the helper made cross cores first. (2) the
weight tiles prefetched 1, 2 or 4 tiles ahead when rows are few: no
gain (1094-1181k vs 1132-1272k cycles). The single-thread encode is itself
1.6x off its bound (qkv +120k, out +60k, ff +210k, attention +90k over
the bytes): per-block work of 16-row tiles for 5-9 rows, and every
product's halves crossing cores with two threads. A split that keeps each
thread's numbers local (heads per thread for Q, K, V and attention, the
output and second feed-forward products split by inputs with one sum of
partials, as tensor-parallel inference does) is the approach left.
Tensor-parallel (11:23-11:28 UTC, exp/embed-tp, not merged; there
behind MINIDB_EMBED_TP=1): each thread its own copy of the rows and half
of the heads (queries, keys, values, attention), the output product over
its half of the inputs (one thread adds the bias), the first feed-forward
product half the outputs, the second over that half as inputs (the GELU
offset with the weights' sum over half the inputs, Amx8Mat.sum_lo; Act8
input ranges, act8_inputs), both add the two partial sums and normalize:
two meetings a layer, one helper job a text. Cosines worst 0.99805, avg
0.99962. In-process A/B: 1274-1393k vs 1209-1298k cycles an encode (no
gain). Per lane and text: qkv 209k, attention 90-95k (6 heads cost what
12 did: fixed costs a call), output product 158k (all outputs over half
the inputs: the per-block work stays), meetings 44-51k each, the two
norms 75-81k each (adding the other core's 12 KB of sums: ~13k cycles a
meeting), first and second feed-forward 261-278k / 200-226k. Lines that
cross cores are dear on this machine; the per-16-output-block work for
5-9 rows (tiles of 16 rows, sums stored and read back) is what the
products spend beyond the weights.
VNNI for few rows (11:29-11:31 UTC, exp/embed-vnni, not merged): a
product of up to 16 rows as vpdpbusd sums of each row's 4 input bytes
against a row of the packed weight tiles (16 outputs x 4 inputs; signed
inputs as x + 128, 128 times the weights' integer sum taken off), all
rows' sums in registers, put out as the tiles' are: bit-identical
vectors, but 300 short texts 168 -> 398 ms. The tiles' multiply is not
the cost (16 cycles per 1 KB of weights); VNNI's 2 x 64 multiply-adds a
cycle are. Also measured (11:32 UTC): 1000 instead of 2000 lists at 1M
(nlist = sqrt(n)): r95 CPU 144-147 vs 152-158 us (recall 0.988 vs 0.977),
r99 174-194 vs 202-229 us, exact 300-402 vs 291-313 us: within noise,
the exact search maybe slower; not changed.
Speed step after the compound view types (11:47 UTC): a short text's
attention as one job instead of split by heads over the helper
(parts_for on T*T*h): in-process A/B 1096-1132k vs 1122-1204k cycles an
encode: no gain, undone.

## single-row changes: nothing that grows with the table (17:05-18:05 UTC, speed step, main)
Found by timing one-row statements after the fact: on 1M rows in memory
(id INTEGER PRIMARY KEY, a INT with an index, u TEXT UNIQUE) an UPDATE by
id took 16 ms, OR REPLACE of a row 80 ms; SQLite 5-10 us. Causes: an UPDATE
compared its row with every other for each unique key, also keys it did
not change; every UPDATE, DELETE and REPLACE made the key lookup
(Table.keyidx) stale; REPLACE put the new row last and sorted the table; an
INSERT of 16+ rows hashed the whole table first; upserts took a savepoint
(a copy of all row pointers) for one row; flag arrays as long as the table
were cleared and searched. Now the lookup follows the changed rows
(keyidx.c), a replaced row stays where it is, rows out of order are merged
in, and the flags come as untouched zero pages (arena_alloc_sparse).
Microseconds per statement, 1M rows, 2 cores Xeon 2.30 GHz (before: medians
of 60 statements; now of 3000, building the lookup once, ~250 ms, included):

| | insert in the middle | OR REPLACE, new row | OR REPLACE, same row | upsert by id | upsert by key | UPDATE by id | UPDATE of the key | DELETE by id |
|---|---|---|---|---|---|---|---|---|
| before | 74136 | 14754 | 80133 | 17354 | 16874 | 16061 | 16352 | 732 |
| now | 510 | 95 | 105 | 19 | 108 | 23-30 | 139 | 380 |

On a file, each statement a commit: OR REPLACE 85042 -> 94, upsert 13548 ->
93, UPDATE of the key 14597 -> 99, UPDATE by id 97 -> 95 us. 10,000 rows in
memory: 80-430 -> 5-11 us. Benchmarks of tests/bench.py unchanged (medians
of 7: single_inserts 0.096 -> 0.095 s, load_rows 0.057 -> 0.054 s).
Checked with tools/probe_keyidx.py (6,000 seeds).

## commits: waiting statements share a sync (19:45-20:15 UTC, main)
10,000 single-row INSERTs in one script took 1 s: 16 us of our own time
each, 33 us in the kernel, 50 us waiting for the disk. Two ways:
- **Pages next to each other (dropped).** A commit of one row writes 4 pages
  that were scattered over the file (2.6 runs on average); a raw test says
  a sync after 4 scattered pages takes 113-124 us, after a run of 4 70-88.
  The allocator was made to take the smallest run of free pages that holds
  a commit, to put resting leaves into gaps, and to add 16 pages when no
  run was left: 1.01 runs per commit for appends, 2.0 for random UPDATEs.
  But single_inserts 0.970 -> 0.974 s, server_commit_8 0.128 -> 0.126, a
  100,000-row file 0.956 -> 0.914: below the 5% a change must bring (in a
  small file the pages are neighbours anyway). Undone; worth another look
  on a disk where each request costs.
- **One sync for what waits (default).** The client has sent the next
  statements already and gets an answer only when it is durable, so the
  sync can wait until they have run, too: as the server's group commit,
  within one connection. SPEC "Command line": statements still run in
  order, each as soon as it is read, a printed line is confirmed; only
  the lines of up to 2 ms of statements come together. Not grouped: any
  other statement (it ends the group first), transactions, statements
  over 16 KB, changes through stand-ins. The first version printed before
  it gave the file's lock back: three processes whose output one reader
  takes in turn stood still for each other (found by the probe).
Table of 100,000 rows not in memory yet: a change through a stand-in is
charged 500 rows more when others wait, so the table is read after ~200.
Checked with tools/probe_commit_groups.py (360 scripts, 100,000 lines, 72
x 6 kills), crash tests and probe_procs. Not done: pipelined requests
(`--requests`), which commit one by one ("many" exists for them).

## joins: conditions carried over, and hash tables (20:05-20:55 UTC, main)
The benchmark's join (big.id BETWEEN a AND a + 2000, tags.big_id = big.id
for every tenth id) looked up tags once for each of 2000 rows; SQLite was
twice as fast because it reads the range from tags' index. A comparison of
plans over random joins (tools/probe_join_plans.py) showed SQLite's plan in
48% of 3000 queries, and a wrong answer in 2.5% (BETWEEN on another table
taken for a rowid range: fixed first).
- Conditions follow equalities (access_derive); estimates closer to
  SQLite's: a range with one bound a quarter of the rows, with two 1/64, a
  rowid list one row each, 7% dropped per other condition. Same plan now
  84%, same loop order 95%, same row order without ORDER BY 98.6%.
- The outermost table is read by a scan of that table alone with WHERE's
  terms on it, so everything one-table scans can do (index ranges, texts
  and numbers tested on column copies) works in joins.
- An equality no index can look up (NOCASE columns, TEXT = INT, an
  expression, a small table without an index) was a scan of the level for
  every outer row; now a hash table made the second time the level starts.
  200 random joins over 600-1200 row tables of mixed types: 6.65 -> 0.06 s.
- Of several usable indexes the one with fewer rows is taken (WHERE status
  = 'open' AND cust = 5 took the first named).
join3 0.028-0.039 -> 0.010-0.011 s (medians of 5, 2 cores Xeon 2.30 GHz);
other benchmarks unchanged. Then (21:00 UTC) conditions that hold by the
way a row was found (the equality of a rowid or index lookup, all of the
outermost table's when its scan is exact) are not evaluated again: the
engine's own time per join of the benchmark 360 -> 90 -> 31 us (SQLite 135). 12,000 random joins (8000 with mixed types)
agree with sqlite3.

## range queries: what a short statement costs (21:05-21:45 UTC, main)
1000 range queries of the benchmark took 67 ms at a plain client, the
engine's own work 10: handing over each line woke the reader (about 10 us),
30 ms went into the copy of a column (every row referenced) and its second
copy in the index's order, 3.5 ms into formatting doubles by printf.
- Lines wait while quick statements follow each other (output.h out_next:
  after 8 under 0.1 ms, at most 0.3 ms): 50,000 index lookups at that
  client 600-830 -> 260-360 ms; in the benchmark, whose Python client is
  the slower side, no change.
- The copy in the index's order is made straight from the rows on all
  cores (12-15 ms for 1M rows instead of 30-38 for both), and keeps
  running sums of integer columns: count(*), sum(grp) over 3500 rows of an
  index 28 -> 5.6 us, whatever the range's length.
- Rows that arrive sorted need no sort keys and no heap, and a double is
  printed in 50-70 ns (realtext.c; 36 million values equal to the C
  library's digits): ORDER BY val, id LIMIT 10 13 -> 4.2 us.
Benchmark range 0.048 -> 0.029 s (medians of 7), 0.067 -> 0.033 s at the
plain client.

## statements: waiting SELECTs on all cores (proposal exp/statements-parallel at 3cd9d78, reviewed 21:46-22:40 UTC)
Idea (the explorer's): a client that does not wait for answers leaves
several statements in the input while one runs on one core. For SELECTs
the order they run in shows only in the order of the answers, so a run of
them is worked on by several sessions over the same tables; anything else
is a barrier. Reader sessions hold references to the main session's
tables, as the server's do; the main thread runs statements too (waking a
sleeping thread takes 0.05-1.6 ms here); a run starts when the recent
SELECTs took 20 us or more and ends when they turn out short or wait for
one lock; a reader gives back what is not for it. How it works and when is
in src/pipeline.h.
Considered with it: (B) one pass for several searches of the same shape
(the centroid pass as one matrix product; only for vector searches, not
built); (C) preparing the next statements on the idle core (parsing,
literals, embed(); gains only the constant part, not built).
Numbers at the review (main against the merge, medians
of 3-5 alternated runs, seconds, 2 cores Xeon 2.30 GHz):

| benchmark | serial | parallel | | benchmark | serial | parallel |
|---|---|---|---|---|---|---|
| vec_index_query | 0.011-0.014 | 0.008-0.010 | | vec1m_scan | 0.020 | 0.011 |
| vec_filter50 | 0.007-0.009 | 0.005 | | vec1m_r95 | 0.009 | 0.010 (best 0.006) |
| vec_filter1 | 0.010-0.011 | 0.006-0.007 | | vec1m_r99, _f10, _f1, _f01 | 0.014, 0.012, 0.010, 0.008 | 0.010, 0.008, 0.007, 0.004 |
| keyword | 0.022-0.024 | 0.018-0.019 | | vec1m_exact, _f10 | 0.020, 0.014 | 0.013, 0.008 |
| hybrid | 0.030 | 0.015 | | group_by | 0.126 | 0.093 |

The explorer's own, three views, are in the merged branch
(proposals/statements-parallel.md at 3cd9d78): x1.3-2.3. One loss at the
review: range 0.031 -> 0.044, because a copy made on all cores since
today (ordcopy.c) is made by one thread inside a run while the other
waits for it. Fixed after the merge (22:40 UTC): statements that wait for
a cache set's build lock take jobs of the thread that builds
(threads_shared, threads_lock): range 0.034 with it, 0.032 serial.
Checked at the review: full tests in the three settings (on, off, every
pair side by side), the gate, statements_check.sh, 14 probes with every
pair side by side in the fast build and under the thread sanitizer.
Strengths: every read that takes 20 us or more, for any client that does
not wait. Weaknesses: the read path must stay safe for threads (it had to
for the server); nothing for key lookups, for tables not in memory yet,
for `--requests` and for the server's connections.
Decision: new default.
Second proposal on the branch (reviewed at 7e2eeed, 2026-12-22 23:20 UTC):
with 7 or more workers the main thread only hands statements out
(HELP_BELOW in pipeline.c). Dropped, the branch is not merged again: no
machine with 8 cores was there to measure it, and by the same kind of
reasoning it costs more than it saves. In a batch of alike statements
(all benchmarks) the window of 8 per thread lasts 8 rounds, so the
workers never run dry while the main thread runs one, and giving up its
share costs 1/8 of the throughput; it helps only when the main thread
happens to take a statement 60 times as long as those behind it. If a
machine with 8 cores or more shows workers waiting (statements_bench.py
with a mixed batch), hand out from the workers instead.

## statements: long statements parsed ahead (proposal exp/statements-ahead at da5b9ba, reviewed 01:46-02:10 UTC, 2026-12-23)
Idea (the explorer's; approach C of "waiting SELECTs on all cores"): a load
of INSERTs with many literal rows spends 35% of its instructions parsing
them. Parsing needs no table, so while the main thread runs a statement a
second one parses the next two into arenas of its own; the main thread
takes the tree when the statement's turn has come, or parses itself when
the other has not begun. What it took: two statements ahead (with one,
x1.04), input in pieces of 1 MB once such a statement was seen (the next
one was whole in memory for 35% of the statements with a 64 KB pipe, now
for 96%), the thread awake for 0.1 ms after a parse (waking it takes 20-60
us). How it works and when it leaves statements alone: src/ahead.h.
Numbers at the review (main a00aa56 against its merge with the proposal,
2 cores Xeon 2.30 GHz, medians in turn):

| | main | ahead |
|---|---|---|
| load_rows, 5 and 9 runs each | 0.663, 0.603 s (best 0.592, 0.509) | 0.520, 0.498 s (best 0.491, 0.447) |
| tools/statements_load.py: before the COMMIT / the COMMIT | 0.290 / 0.276 s | 0.195 / 0.287 s |
| the same in memory | 0.327 s | 0.198 s |
| pk_lookup, single_inserts, keyword, hybrid, range | 0.265, 0.032, 0.017, 0.014, 0.035 | 0.262, 0.036, 0.018, 0.017, 0.030 (best times equal) |

Checked: the gate; the full tests for ahead, parallel, serial and with
every statement parsed ahead (also in the checking build);
statements_check.sh; clang. The explorer's runs under the thread
sanitizer had no report.
Strengths: bulk loads from any client that does not wait for each answer.
Weaknesses: one thread more, and up to three trees in memory; nothing for
short statements, `--requests` and the server; the COMMIT is now more than
half of a load.
Decision: new default. Next for loads: the COMMIT encodes each row into a
buffer, copies it into a malloc'ed cell, then into a page, then into the
pager's buffer; appended rows could be encoded as cells at once and packed
into pages without the copies, on several threads (under "Ideas").

## row_write: rows encoded as finished cells (proposal exp/row_write-cells at 3215b8b, reviewed 03:33-03:40 UTC, 2026-12-23)
Idea (the explorer's): the COMMIT of a load spent 70 of its 260 ms making a
malloc'ed cell of every row it had just encoded, 20 more freeing them. A row
that fits a leaf is now written as the finished cell (header and values, one
size pass, one reserve) and its BtChange says so; apply_leaf takes it as it
is. Rows for a chain of pages go the old way. Batches end at the same rows,
so the file is the same byte for byte, which is the test
(tools/row_write_same.py, in the gate). Integers and lengths are written
with one store on little-endian machines (both methods gain).
Numbers at the review (main 3ff172f against its merge with the proposal,
2 cores Xeon 2.30 GHz, medians in turn): tools/row_write_load.py, 9 runs:
load 0.446 -> 0.379 s, its COMMIT 0.258 -> 0.189; tests/bench.py, 7 runs:
load_rows 0.530 -> 0.429 s, single_inserts 0.034 -> 0.030,
vec_index_insert 0.049 both.
Checked: the gate; full tests and the checking quick run with both methods;
the files of 230 scripts and random loads compared; probe_crash_big.py and
probe_crash_branch.py (24 kills, 0 problems); clang.
Strengths: every commit of many rows. Weaknesses: none found; two ways to
make a cell must stay the same (the file comparison checks it).
Decision: new default. (exp/statements-ahead at 5c3d50d is the merged
da5b9ba with main merged in: nothing new to decide.)

## join: SQLite's planner modelled, and the order of its automatic indexes (22:50-00:05 UTC, main)

Idea: expected answers taken from SQLite contain the order of rows SQL
leaves open (no ORDER BY, ties, group_concat, LIMIT). It follows from the
plan, so the plan has to be the same. Two steps:

1. A table without an index on the joined column: SQLite builds an
   automatic covering index (the columns looked up, then the others the
   query reads, then the rowid) once it expects more than about 47 rounds,
   so equal keys come sorted by the other columns. Here the hash table's
   buckets (hashjoin.c) or the scan take that order (access.c make_order;
   tables up to 4096 rows, 256 in a subquery that runs again).
2. The order of the loops: the permutations scored with a few constants
   were replaced by the planner's own model (joincost.c): each way to loop
   over a table with setup, cost per start and rows as integers 10·log2(x),
   the best 12 partial orders kept per level, first for the rows alone,
   then with the cost of sorting them for GROUP BY, DISTINCT, ORDER BY.
   LEFT JOINs take part (their table after those before it), and one whose
   rows of NULLs a WHERE or an inner ON rejects is an inner join.

Results (python sqlite3 3.55, share of queries with the same order of rows):

| tools/probe_row_order.py | before | automatic order | with the planner |
|---|---|---|---|
| --index 0 | 79.5% | 92.5% | 100.0% |
| --index 1 | 87.6% | 91.4% | 99.8% |
| --index 0 --rows 60 | 67.0% | 88.7% | 100.0% |

tools/probe_join_plans.py (30% LEFT JOIN): same loop order 1645 -> 1997 of
2000. Speed (1M rows of nothing but joins on 20,000 / 60,000 / 60,000 row
tables): `c LEFT JOIN o JOIN t` 96 -> 33 ms, with a condition on t 64 -> 5,
a correlated subquery over a join 118 -> 107 (it keeps its plan); a small
3-way join costs 2.5 us more to plan (25 us each before).
What was in the way: a condition matched by a LEFT JOIN's row that another
ON then drops still counts as a match (no row of NULLs); subqueries have
to be bound before planning (they name columns an index has to hold).
Left out: `x IS y` as a lookup, OR by several indexes, windows' sorts.
Decision: default; the old scoring is gone (same interface, nothing it did better).

## executor: subqueries, WITH tables and views folded into their query (00:10-00:30 UTC 23 Dec, main)

Idea: a view or a FROM subquery was always stored in a temporary table
before the query read it: a search by a distance computed in a subquery
scanned and stored every row, a lookup in a view cost the whole view.
SQLite's query flattener puts such a query in place of the FROM item.
Here (src/fold.c) that is done on the syntax tree, once, before the
tables open: every name in the subquery is resolved against the catalog
and becomes a star reference (Expr.star, as the columns of `*` already
were: source and column number, immune to the outer query's names);
WHERE is ANDed to the outer WHERE, or to the ON of a LEFT JOIN; binding
puts a copy of a result expression where its name stands (Source.flat).
Views in views, joins in views (up to 8 tables), names from column
lists, ":1" names and ORDER BY (taken over, or dropped where it shows
nothing) included. Whatever does not resolve or qualify (DISTINCT, GROUP
BY, LIMIT, windows, compounds, subqueries inside, embed(), random(),
expressions on the right of a LEFT JOIN, more than 4000 nodes) is left as
it was, so errors stay the same.
Considered: pushing WHERE into the stored subquery (keeps the storing,
no help for joins or top-k); folding after binding (columns would have to
be renumbered in bound trees that caches point into).
Results: everything above; probe_nested 102,000 statements 0 new
differences; the full tests pass unchanged. Order of rows with 40% of
the tables as subqueries (probe_row_order --subs 0.4): 94.4 -> 96.3%.
Weakness: an expression named in several places is computed for each
(SQLite does the same); embed() is left out for that reason.
Decision: default, no switch (stored tables remain for the rest).

## storage: column indexes that follow every change (08:33 UTC 23 Dec, main)

Idea: an index is two arrays sorted by key (positions, 8-byte prefixes),
quicker to search and to walk than a B-tree, but until now any change of an
indexed column, and any range or walk after an INSERT, sorted all rows again
(1M rows: 550 ms). A change now only leaves a note (row appended, changed or
deleted; deleted rows keep their number in the arrays). A lookup then either
reads its few entries and looks at the noted rows one by one, or, when it is
wide or many lookups have paid for the notes, merges them in: entries
dropped and renumbered in blocks of 1024 (vector code), new ones put in from
the end with memmove, in place unless a clone or the running statement reads
the arrays.
Results (300k rows, one change and one lookup, ms, before -> after; sqlite3):
INSERT + ORDER BY day DESC LIMIT 5 102 -> 0.08 (0.02), UPDATE of the day + the
same 101 -> 0.39 (0.02), INSERT + range 15 -> 0.08 (0.10), UPDATE + equality
0.79 -> 0.12 (0.06), DELETE + range 17 -> 0.17 (0.12). 1M rows: merge 0.3 ms
at the end of the order, 1.6 ms in the middle.
Considered: a B-tree per index (each change log n, but lookups and walks two to
three times slower, and more memory); a second small sorted array beside the
large one (every reader would have to merge; the notes do that only for the
few lookups after a change).
Weakness: a walk over the whole order after a change in the middle still moves
half of the arrays (1-2 ms per million rows).
Decision: default, replaces "wanted twice, then sorted" for these changes.

## executor: recursions without a query per row (09:09 UTC 23 Dec, main)

Idea: SQLite's queue gives the recursive select one row at a time. Here each
row was a whole run_select: names bound, joins planned (2.5-3 us, 9,000
instructions). (1) A recursive select that is only expressions on the
recursive table (most: series, dates, splitting a text) is evaluated
directly on the row once its first run has bound it. (2) A join runs for up
to 4096 rows of the queue at once when the recursive table is its outermost
loop: the same rows in the same order as one after the other, and one
generation of a tree becomes an ordinary join (index lookups in bulk, hash
tables). It stays outermost (FromItem.leads); the select may not see which
rows come together (no DISTINCT, ORDER BY, right side of LEFT JOIN, RIGHT
JOIN, subquery on the recursive table).
Results (ms, before -> after, sqlite3 in brackets): 1M numbers 964 -> 101
(133), UNION over 300,000 562 -> 154 (297), 73,000 dates 107 -> 31 (27), a
tree of 41,000 rows 87 -> 7.4 (19), a graph walk of 29,500 rows 92 -> 4.5
(15), the same without an index 11 -> 2.4 (3.7).
Weakness: a chain (each row leads to one other) still runs a query per row
(3 us), as do depth-first walks (ORDER BY in the recursion).
Ideas: keep the planned Scan between steps; drop rows of a recursion read
once by a plain scan (they are kept until the statement ends).

## storage: unique keys by row pointer and hash (09:24 UTC 23 Dec, main)

Idea: the lookups for duplicates (one kept per table and key, one per
statement for its own new rows) were hash maps that copied each key's bytes:
a malloc and 90 bytes per key and row, 60% of a load. Now both are open
addressing over 16-byte slots {hash, Row *} (kept) and 8-byte slots {tag,
row number} (statement); keys are compared in the rows, and a key's hash is
computed once per new row for all three uses.
Results (1M rows, name TEXT UNIQUE; before -> after, sqlite3): load 1.87 ->
0.57 s (0.80), making the kept lookup 300 -> 55 ms, dropping it with a rolled
back table 205 -> 3 ms (now it goes back to the table as it was, minus the
changes: keyidx.c keys_return).
Weakness: a slot may point to a row that was just replaced: rows that keep
their key take over its slot before the old row goes (keys_out).
Decision: default; the maps stay for unique indexes on expressions.

## executor: upserts of many rows together (09:41 UTC 23 Dec, main)

Idea: INSERT … ON CONFLICT ran row by row (each sees the rows before it):
names bound, constraints parsed, an INSERT or UPDATE of one row, 2-9 us, in a
savepoint that copies the table's row pointers. Now (1) defaults and
generated columns of all rows, (2) row after row in memory what it meets (the
kept key lookup, a hash of the new rows so far) and what that row becomes,
with every check, (3) one INSERT of the new rows, one UPDATE of the changed.
Nothing is stored before (3), so whatever does not fit (several clauses,
RETURNING, OR …, subqueries, a DO UPDATE of a key, FTS tables) and every error
simply goes the old way, which reports it in SQLite's order.
Results (ms, before -> after, sqlite3): 20,000 conflicts 45 -> 21 (24-31), with
CHECK, NOT NULL, a generated column 177 -> 24 (16), new rows 59 -> 11 (16), DO
NOTHING 31 -> 7 (8); two rows into 1M 0.83 -> 0.035 (0.028).
Decision: default; the old loop stays for the rest.

## statements: side by side on a file that was opened (2027-01-02, main agent)
Until now a run of waiting SELECTs on several threads began only when **every** table of the
database was in memory. In a process that made its tables (as the benchmarks do) that is always so;
in one that opens a file it is so once each table has been read whole, which a large one that nobody
scans never is. Found by timing the hybrid search on a file instead of a fresh load: 650 us against 340.

Now the reader sessions get the main one's pager, and the main session keeps the generation it sees
pinned while a run lasts (`store_all_steady`); they read what a statement needs from the file, as the
server's sessions always did. Two things go back to the main session: an index that the file lacks
(it is made once, `cold.c make_index`), and a large table that is needed whole (`Db.table_wanted`): it
reads that on all cores, a reader on one (without this 30 hybrid searches from the start of a process
took 1,142 ms, not 668).

Results (2027-01-02, ARM64, 2 cores; 200,000 x 384 vectors and 200,000 texts in a file, medians of 5,
alternately with 15c03e3):

| | before | after |
|---|---|---|
| a process with 30 / 300 vector searches, from start to end | 77 / 345 ms | 51 / 180 ms |
| … with 30 keyword / 30 hybrid searches | 23 / 661 ms | 14 / 669 ms |
| a vector search while its table is in the file / in memory | 1,053 / 355 us | 508 / 173 us |
| keyword / hybrid search after the first ones | 93 / 661 us | 63 / 323 us |

tests/bench.py does not show it: its processes load their data themselves, but for open_query.
Checked by tools/statements_open.py (with the pin taken out it finds 18 wrong answers in 1,050),
all cold probes with their queries side by side (`MINIDB_COLD_TOGETHER=1`), and the thread sanitizer with
tables of 40 rows counted as large. That found two races that the server had, too: `Table.cold` read
without its accessor (subgroups.c, subranges.c), and a row count asked for while names are only
bound (starjoin.c).

## statements: answers in batches (proposal exp/statements-batched at f8ac4c2, reviewed 12:10-12:56 UTC, 2026-12-23)
Decision: **new default**; `ahead` stays as a method. Read: 137 lines of
pipeline.c, a flag in the reader; nothing in the file format, build.sh or
the core types. Merged with main at 6ae73f4 in a worktree: tools/gate.sh ok
with the method on and with MINIDB_STATEMENTS=ahead (6388/6388, checking
1820/1820), clang without warnings, statements_check.sh --quick ok on the
fast and the checking build. Main's own A/B (tools/statements_ab.py, 6 runs
each in turn, 2 cores Xeon 2.10GHz, medians in ms; the machine was compiling
now and then): vec1m_r95 6.9 -> 6.3, r95_f10 7.5 -> 6.6, r95_f1 6.3 -> 5.8,
r95_f01 5.1 -> 4.0, r99 8.1 -> 6.4, r99_f10 7.5 -> 5.7, exact 11.7 -> 9.9,
exact_f10 10.7 -> 7.4, exact_f1 7.8 -> 5.4, exact_f01 5.3 -> 4.0; vec_exact
2.3 -> 2.3, vec_index_query 9.4 -> 10.6 (best 7.5 -> 7.3), vec_filter1 5.4 ->
4.7, keyword 19.8 -> 18.7, hybrid 14.8 -> 14.9, range 31.9 -> 34.8 (best 27.3
-> 24.4), join3 7.5 -> 7.2, load_rows 547 -> 570, group_by 86 -> 88: gains
for searches of 100 us and more, noise elsewhere. The cost, an answer that
waits for others up to 4 ms while every core runs a statement, cannot stall
a client that waits for its answers (checked by statements_batches.py).

What the proposal said (its numbers are the explorer's):

Area statements, the part nobody had measured: what a run of waiting
SELECTs costs outside the statements themselves. A client that sends 50
searches at once (tests/bench.py does, as every client that does not wait
for answers) is itself a program on the same two cores. Every answer line
handed to the system wakes it (in the benchmark harness two threads: one
reads the line, one parses it), and it wakes on a core that a statement is
running on: as a rule on the writer's, because the client has waited and
the writer has not. The methods parallel and ahead write every answer by
itself, with the lock held that every thread needs when its statement
ends.

`batched` is `ahead` plus this (src/pipeline.c, "method batched"):
- The answers of a run wait in a buffer and are handed over together: one
  more answer for every 4 us a statement of the run takes (4 to 64:
  MINIDB_STATEMENTS_BATCH), or after 4 ms (MINIDB_STATEMENTS_BATCH_US;
  looked at when a statement ends). What the client reads after the engine
  is done is work it could have done meanwhile, so quick statements get
  small batches: at some microseconds of the client's time an answer, a
  batch costs it about what two statements cost the engine.
- Nothing waits when it should not: answers go out at once when no
  statement waits to be begun (a core is free for the client, or will be:
  approach C below), when the last waiting statement is taken, when the
  run's statements take 4 ms or more themselves, and before the main
  thread waits for input or for answers. A client that waits for its
  answers before it sends more never waits for a held one.
- One thread at a time writes, without the lock: the others go on with
  their statements while the writer is pushed off its core by the client.
  (Seen in the event log of the first version: a write of 13 answers took
  200 us, and the other thread stood at the lock for 150 us of them.)
  Answers stay in input order; with more than 4 MB waiting, the next
  thread waits for the writer (a client that does not read).
- The input pipe is widened to 1 MB (reader_widen, as method ahead does
  for long INSERTs) at the first read that comes back full: the client's
  writer is done at once instead of waking for every 64 KB.
Statements that are not run side by side (too short, not SELECTs) are
untouched, and so are `ahead`, `parallel` and `serial`.

Where the time of a block of 50 searches goes (1M x 384, recall 0.95, 2
cores; measured before building anything, 10:00-10:40 CET):
- the engine alone, input from a file: 140 us a search on one thread, 80 us
  wall on two: 4.0 ms a block (each query once; the same 50 again: 3.0);
- through the harness (bench.Engine): 5.1-5.5 ms when one block follows
  the other at once, 6.2-6.7 after 2-50 ms without work, 7.5-7.9 after
  0.3 s. The bench always pauses before a measured part.
- an event log of such blocks (scratch build, clock_gettime at reads, job
  starts and ends, writes): both threads run statements nearly all the
  time, but a statement takes 160-200 us there against 137 in the engine
  alone (every phase of a search is 15-40% slower: parse 13 -> 17 us,
  centroid pass 23 -> 32, lists 69 -> 79, exact rows 16 -> 18), the first
  two statements of each thread after a pause 250-350 us, 41-49 writes a
  block.

Three approaches to the cost of talking to the client during a run:
- (A) **answers in batches**, the input taken at once: built, see above.
  Strengths: small, inside pipeline.c and reader.c. Weaknesses: an answer
  can wait for others; the right batch depends on the client.
- (B) a thread of its own for the pipes, so that no statement thread sits
  in read() or write(). Not built: a third thread on two cores, and the
  client is woken as often as before. The useful half of it is in A: the
  writing happens without the lock.
- (C, unusual) **answers only when a core is free for the client**: no
  time or count, the engine writes when one of its threads has nothing to
  begin. Built as one of A's rules. Alone it is "everything at the end" for
  a run that never runs dry: measured as that (scratch build: block 6.3 ->
  5.1 ms, but the bench's keyword part 15.0 -> 17.5 ms, 200 short answers
  left for the client to parse after the engine had finished), which is why
  A's batches are bounded.

Results (2026-12-23 11:08-11:19 CET, 2 cores, Intel(R) Xeon(R) Processor @ 2.10GHz (model 207), AVX-512 + AMX; full sizes)
The machine is noisy (the same program differs by 10% between minutes,
benchmarks that this branch does not touch move by up to 10% between the
two columns), so the methods alternate: tests/bench.py, 8 runs each,
medians, best times in brackets, milliseconds. This table at 3e0e3f9
(before the merge with main, which touches none of this code); the merged
commit is measured below it.

| Benchmark | current default (ahead) | this method (batched) |
|---|---|---|
| vec1m_r95 / _f10 / _f1 / _f01 | 6.4 (5.2) / 5.6 (4.3) / 5.5 (4.4) / 3.9 (3.2) | 5.3 (4.7) / 4.9 (4.2) / 4.3 (4.1) / 3.3 (2.8): x1.21 / 1.15 / 1.29 / 1.18 |
| vec1m_r99 / _f10 / _f1 / _f01 | 6.2 (5.4) / 5.6 (4.7) / 5.4 (4.0) / 3.7 (3.1) | 6.0 (5.2) / 5.0 (4.2) / 4.7 (3.9) / 3.6 (2.7): x1.02 / 1.12 / 1.16 / 1.03 |
| vec1m_exact / _f10 / _f1 / _f01 | 8.5 (7.3) / 7.2 (6.0) / 5.5 (4.3) / 4.0 (3.1) | 7.3 (6.7) / 5.9 (5.1) / 4.7 (4.0) / 3.0 (2.7): x1.16 / 1.23 / 1.17 / 1.35 |
| vec1m_scan | 9.3 (7.9) | 8.6 (7.2): x1.09 |
| vec_exact / vec_index_query | 1.6 (1.4) / 7.3 (5.2) | 1.4 (1.2) / 7.0 (5.3): x1.14 / 1.04 |
| vec_filter50 / vec_filter1 | 4.0 (3.0) / 5.7 (4.0) | 3.4 (2.9) / 4.3 (3.5): x1.16 / 1.30 |
| keyword / hybrid | 19.6 (14.3) / 13.9 (11.9) | 16.8 (13.7) / 13.9 (11.1): x1.17 / 1.00 |
| range / join3 | 30.7 (24.5) / 7.6 (6.7) | 28.1 (21.9) / 6.7 (5.5): x1.09 / 1.13 |
| not touched: group_by / pk_lookup / index_lookup | 80.2 (78.2) / 327.6 / 579.8 | 88.3 (79.2) / 330.8 / 547.6: x0.91 / 0.99 / 1.06 |
| not touched: load_rows / vec_index_build / vec1m_build / pk_lookup_prepared | 414.5 / 38.9 / 82.4 / 262.1 | 415.3 / 37.3 / 91.9 / 251.2: x1.00 / 1.04 / 0.90 / 1.04 |

The 21 benchmarks that send SELECTs to run side by side: x1.14 together
(geometric mean); the 7 others x0.99 (noise: --requests, CREATE VECTOR
INDEX and loads never reach this code; group_by's five queries of 16 ms
are written at once by both methods, in the first A/B below it was
x1.12).
Command to repeat them: `python3 tools/statements_ab.py -n 8 --modes ahead,batched --only "vec1m*,vec_exact,vec_index_build,vec_index_query,vec_filter50,vec_filter1,keyword,hybrid,range,join3,group_by,pk_lookup,index_lookup"`

At the merged commit 751504b (12:15-12:42 CET, the same way):
- 6 runs each: vec1m_r95 6.9 (5.8) -> 7.2 (4.9) x0.96, the other eleven
  vec1m searches x1.26-1.55 (r99 9.0 -> 5.9, exact 9.3 -> 7.4, exact_f10
  8.8 -> 6.1, r95_f1 6.6 -> 4.6), vec1m_scan 10.0 -> 8.0 x1.24,
  vec_filter50 4.9 -> 3.4 x1.41, vec_index_query 8.8 -> 8.2 x1.07, hybrid
  13.6 -> 12.6 x1.08, join3 8.9 -> 6.3 x1.42; keyword 17.3 (15.8) -> 19.1
  (15.0) x0.90 and range 25.6 -> 27.8 x0.92 in that half hour, so these
  again:
- 10 runs each of keyword, range, join3, group_by alone: keyword 16.2
  (14.7) -> 15.9 (14.6) x1.02, range 27.8 (26.1) -> 26.7 (23.6) x1.05,
  join3 7.5 (6.4) -> 6.6 (5.3) x1.14, group_by 81.4 -> 81.6 x1.00.
So: vector searches and joins x1.1-1.4, keyword and range searches the
same within the noise (+-10% between runs here), nothing slower.

How the batch size was chosen (the same bench, earlier versions of the
method; geometric mean over the same benchmarks):
- batches of 16 or 1 ms, written with the lock held, 6 runs each: x1.06
  (vec1m x0.90-1.23, keyword x1.13);
- batches of 16 or 1 ms against 64 or 4 ms, written without the lock, 7
  runs each of three: x1.12 and x1.15 (vec1m_r95_f01 x1.21 and x1.48,
  vec_filter1 x1.09 and x1.30, keyword x1.00 and x1.03, range x1.02 and
  x0.95): searches want the larger batch, short statements not; hence
  the batch by the statements' time.
Blocks as the bench sends them, but each query once and many blocks
(tools/statements_blocks.py, 30 blocks x 3 rounds, pause 50 ms, file;
first version, 16 or 1 ms): vec r95 6.58 -> 5.82 ms a block (x1.13;
everything at the end 5.47), keyword 13.26 -> 12.55 ms for 200 (x1.06;
everything at the end 13.12; serial 18.28).
The engine alone is not changed by it: 24,000 keyword searches from a file
73 us each serial, 45-55 ahead, 45 batched.

Risks and open points
- An answer can wait for the statements that are running when all cores
  have taken one and more wait behind them: quick statements followed by
  slow ones followed by more (when the slow ones are the last, the answers
  go out as the last is taken: check 2). The serial engine holds lines of
  quick statements the same way (output.c: "at most about HOLD_US and one
  statement"). Closing it would take a thread that watches the clock.
- The batch assumes a client that needs some microseconds an answer (the
  harness: 6-12). A much slower client would do better with smaller
  batches, a much faster one with larger; both variables are there.
- Not from this method, seen on the way (for "Ideas"):
  - A search in a bench block takes 160-200 us against 95-137 in the
    engine alone, all phases alike: the cores' second-level caches are
    shared with the client between blocks and during them. What a search
    reads every time (the lists' means in bytes, 768 KB at 1M rows, then
    7 arrays of nlist floats) is the largest part that is the same for
    every query: a level above the lists (groups of lists with rigorous
    bounds, the lists of a group scored only when its bound is reached)
    would shrink it to about 100 KB. It failed once with 44 coarse groups
    ("groups for the centroid pass"); the bench data wants groups as fine
    as its 300 clusters (lists of one cluster are 10 degrees apart,
    clusters 90).
  - The 1-bit scan (25 cycles a row, 3350 rows a search) could read the
    signs as 4-bit groups through a table of the query's 16 partial sums
    per group (pshufb over 64 rows at once, exact in the query): a layout
    by columns inside blocks of rows. Only unfiltered searches below recall
    1 scan that way.
  - Keyword searches run 1.4-1.6 times faster on two threads, vector
    searches 1.7-2.0: the trace says "runs ended for waiting on each
    other" for some keyword runs; which lock is not known.
  - Thread wake-ups here: 11 us when the core was busy 0.1 ms ago,
    100-130 us after 2 ms or more.

## search: copies follow single changes by notes (2026-12-23 18:20-18:50 UTC, main)
Found by timing searches with a change between them (1M x 384 of the bench,
medians of 25, 2 cores): after one UPDATE or DELETE a search compared all
Row pointers of the table with each copy's (1 ms a copy), and a DELETE
moved the int8 codes of all later rows (up to 384 MB), those of filtered
columns, and made a table of all rows' positions anew.
Now a Table notes the last 256 rowids replaced or deleted with their
versions (rownotes.c; a copy for a transaction continues the notes), and
every copy looks up just these; the int8 copy keeps slots that die
(rowslots.c, packed after about 1000 deletes) instead of closing gaps;
Table.rows and the column copies move their shorter side; positions of
slots come from counts per 256 of them.
| ms a statement | before | now |
|---|---|---|
| search after an UPDATE, no index | 6.0 | 0.45 |
| … with WHERE cat = 7 | 2.5 | 0.62 |
| search after a DELETE, no index | 29 (oldest row: 55) | 0.45 (0.37) |
| … with WHERE | 3.3 (4.7) | 1.2 (0.70) |
| search after an UPDATE, index | 1.17 | 0.41 |
| … with WHERE | 1.7 | 0.29 |
| search after a DELETE, index | 1.02 | 0.28 |
| … with WHERE | 2.2 (2.1) | 0.62 (0.28) |
| the DELETE of the oldest rows | 0.41-0.91 | 0.06 |
Quick benchmarks unchanged (each minimum of 2 runs, all within noise).
The checking build compares what the notes say with all rows and stops at
a difference; it found that a rolled back transaction's versions were
taken for this table's.

## storage: versions of a row array take turns (2026-12-23 19:00-19:42 UTC, main)
Idea: the first change of a transaction copied all Row pointers of the
table (8 MB for 1M rows), as the snapshot keeps the old array; every 64th
copy also took a reference on every row (23 ms).
Two ways tried on the same day, 1M rows, `BEGIN; UPDATE … WHERE id = ?;
COMMIT`, median (mean, worst) of 400, in one process:
- copies as before: 0.82 ms (1.17, 23.3).
- the array written to a file in memory once and mapped privately by each
  version (the system copies the pages written to), pages changed since
  noted and copied into the next mapping: 0.10 ms (0.18, 5.6). Every new
  mapping costs 0.1 ms of page faults and munmap when a query then reads
  rows all over the table. Dropped.
- **kept**: the array that the version before let go becomes the next
  one; the pieces (512 rows) written to since are noted (rows_set,
  rows_push, rows_remove after rows_own) and copied: 0.036 ms (0.045,
  1.6); after a rollback 0.76 -> 0.04. A DELETE from the middle still
  copies (0.8), but into memory it has. The chain of versions may be 4096
  long (was 64) before all rows get references again.
The checking build compares every array made this way with the version's.
Server, 1M x 384 with an index, two clients searching WHERE cat = 7, one
changing rows all the time (with the notes of the entry before): searches
539-645 -> 2167-2559 a second, changes 357-369 -> 425-803.

## server: a table read into memory while others search (2026-12-23 19:20-19:42 UTC, main)
Found with that server test: the first change of a table (and the search
that found the file no longer worth it) read all rows under the lock that
every search then waited for, and the next search made the index in memory
under it: all clients stood still for 3 s.
Now the version being read says so (Table.preparing): others go on with
stand-ins, on pages pinned for them, until the rows and what searches need
(vector lists, keyword index) are in memory. 1M vectors: longest search
3017-3120 -> 6-28 ms; the change that starts it takes 2.1-3.6 s (was
0.9-1.3, and the searches after it 1.8). A vector index from the file is
taken without the int8 copy, which only exact searches need (made at the
first one, 0.8 s): the first search of a process that has the rows in
memory 1.5-1.8 -> 0.7-1.0 s.

## storage: a process per query, continued (2026-12-23 19:45-20:32 UTC, main)
What the 112 application queries still read whole (tasks 200k, comments
300k rows; each query in a process of its own, medians of 7, sqlite3 with
its file in brackets):
- **A LIMIT along an index with more conditions** read the whole range, or
  the table: now the first 64 rows (4 x LIMIT) in the index's order are
  tested, then 4 times as many until enough pass (cold_index.c
  first_passing). `(org_id, at) < (7, x) ORDER BY org_id DESC, at DESC LIMIT
  20` 45 -> 7.8 ms, `body LIKE '%check%' ORDER BY task_id LIMIT 5` 27 -> 1.8.
- **A LIMIT in rowid order over a stream** kept a heap to the end:
  `status = 'open' AND priority = 4 ORDER BY id LIMIT 10 OFFSET 20` 25 -> 2.3.
- **Two columns of an index are enough**: the stored prefixes and rowids are
  a tenth of the table's bytes. Tried first in rowid order (a radix sort of
  the entries: 33 ms, the table itself 25); kept in the index's order, only
  where that does not show, which also groups without a hash table: `user_id,
  count(*) GROUP BY user_id` 47 -> 19 (11), `project_id, status, count(*) …
  LIMIT 10` 43 -> 5.6, `count(DISTINCT user_id)` 25 -> 16 (12), NOT EXISTS over
  comments 88 -> 22 (6).
- **IN and EXISTS sets of close integers as bits** (inset.c): `count(*) … id
  NOT IN (SELECT task_id FROM comments)` 105 -> 40 ms (50); in memory with a
  WHERE inside 89 -> 28 (574).
In memory: `at < x OR (at = x AND id < y) ORDER BY at DESC, id DESC LIMIT
20`, the usual way to write a page without row values, takes the bound its
sides have in common (ixterms.c ix_or_bounds): 1.4-1.8 -> 0.02-0.09 ms.
Left: joins that group a large table (71 ms, sqlite3 16): its rows are read
whole in cold_join.c.

## vector_index: placement checked (proposal exp/vector_index-place at 6280b3f, reviewed 20:36-20:55 UTC, 2026-12-23)
Idea: Without AMX tiles a row is placed into the nearest list of its 3 nearest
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

Results of the explorer (Xeon 2.80 GHz without AMX, 1M bench rows): 50
exact searches 67.9 -> 6.2 lists each, largest radius 1.352 -> 0.621;
hybrid x5.5 (0.207 -> 0.037 s), vec_filter1 x1.2-1.5, vec1m_scan x1.4,
builds the same.
Measured again here (Xeon 2.10 GHz, MINIDB_IVF_NO_AMX=1 so that rows are
placed as without tiles; tools/method_ab.py ivf_place fast checked -n 4,
groups of lists off): hybrid 0.0961 -> 0.0142 s (x6.7), vec_filter1 x1.23,
vec1m_exact x1.07, vec1m_build 0.1033 -> 0.1035, vec_index_insert x0.99;
tools/probe_place.py: 42.9 -> 2.1 of 256 lists, answers as the scan's. With
tiles nothing changes.
Risks:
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
Decision: new default (it only acts on processors without tiles, where it
wins by far and costs nothing measurable); `fast` stays as the other method.

## vector_index: groups of lists (proposal exp/vector_index-tree at 298ae46, reviewed 20:36-20:51 UTC, 2026-12-23)
Idea: Every index search begins with a pass over all lists: the query times
every list's centroid (exact search: 8-bit centroids with rigorous error
bounds) or every list's mean (below recall 1: ivf_est_begin), 768 KB at
1M rows, then arrays of nlist numbers. It is what every search reads
whatever the query, and it has to come back into the second-level cache
after every search (measured here: 118-160k of the 940k cycles of an r95
search, 71 cycles a list where 10 would do from the cache).

A level above the lists: groups of lists whose centroids lie together
(src/ivf_groups.c: the bench's 2000 lists are 300 data clusters of 5-13
lists each, and come out as 331 groups). A search multiplies with the
groups' centres and with the lists of a group only when the group can
matter. Tried before as "groups for the centroid pass"
(exp/vector_index-groups, dropped): 44 coarse groups and a bound taken
before any row was read, which excludes nothing. What works is opening
groups on the way, by what the walk knows then:

**Exact search** (ivf_search.c): the walk's heap holds groups and lists; a
group's bound is |q - g| - R (R: the farthest row of its lists from the
centre; triangle inequality, so below every bound of its lists and the
proof of the exact search stays); a group that comes up is replaced by
its lists. Of equal bounds the nearest centre comes first (many lists and
groups have bound 0: the query is inside). When the walk has to count the
rows that may still matter (the test that sends far queries to the scan),
the groups within the k-th distance are opened first, or the pass over
all lists is made after all when they hold more than a quarter of them.

**Below recall 1** (ivf_est_groups.c; the estimate of ivf_est.c): a list
has five numbers there, made from the query's product with the mean of
its rows, used for "which list next" (the least key) and for "how many of
the nearest rows are expected in the lists not read" (a sum over all
lists through tail tables, by z = (mid - D) * isd). The lists of a group
share bounds for both from one product with the group's centre G: mid =
|q - m|^2 + E >= (|q - G| - rho)^2 + E_min, less what 8-bit products can
be off; key >= that - 2.5 sv * the largest sd; z >= (that - D) * the least
isd. A group is opened (its lists get their numbers: the same ones as
the pass gives them, by the same function and the same integer products)
only when the search cannot do without:
- the next list: while a group's key bound is not above the least key
  known. When the lists near the query are read and the next list is one
  of all the far ones, the bounds (0.6-0.9 for keys of 1.6 here) would
  open every group in turn: more than 4 at once, and the pass over all
  lists is made instead (4% of the r95 searches);
- the rows expected within D: until the groups not opened can hold next
  to nothing of them (a millionth of the least limit there is, by the
  largest tail at their z bound: one distance per group, worked out when
  the search begins);
- the rows a search will read (ivf_est_rows): the same, and no group may
  reach down to the lists that count there;
- a row the query was made from (kin_left): the groups near enough to
  count there.
Until then a group's lists stand in the query's arrays as lists read
do, and the loops of the estimate (least key, the sum, the row count) go
only over the blocks of 16 lists that hold a list of an opened group. So
the search reads the same lists and stops at the same place as without
groups: only a sum within a millionth of its limit could fall the other
way. Not for filters keeping under 2% (the walk asks at once for what
takes every list), nor where groups, sample lists and a few more are over
half the lists (the estimate then goes without: 200,000 bench rows).

What a search below recall 1 multiplies at 1M bench rows: 331 groups'
centres, the 256 sample rows and the means of their ~238 lists (the
spread needs them; kept side by side, 91 KB), and 7-14 lists of the
groups opened: 830 products in 320 KB against 2256 in 866 KB.

Other approaches for the same pass, not built: (B) the means in 4 bits
(half the bytes, looser estimates); (C, unusual) the pass for all waiting
searches at once as one matrix product (needs the queries' vectors before
their statements run). Left for later here: the sample rows relative to
their lists' means (one product a row instead of two: no sample lists at
all; changes the estimate's numbers slightly, also without groups), the
groups' centres relative to the index's `from` (one conversion of the
query instead of two).

Results of the explorer (Xeon 2.80 GHz without AMX, MINIDB_IVF_GROUPS=ab: both
ways in one process, CPU per search, medians of 3 processes): r95 422 -> 388
us, r99 491 -> 471, exact 544 -> 299, r95 cat < 10 233 -> 203, r99 cat < 10
256 -> 224, exact cat < 10 404 -> 156, exact cat = 7 334 -> 109.
Where the estimate's time goes (cycles per r95 search, rdtsc in a scratch
build, the engine alone): without groups the pass over the means 118-160k
(of 940k for the search), the lists' numbers 18-23k, least keys 5k, the
stop tests 21-23k (their sums 13-15k), the row count for "scan instead?"
18k. With groups, before the loops went by blocks: sample rows and lists
33k, groups' centres with their bounds and the first group 49k.

Measured again here (Xeon 2.10 GHz with AMX):
- tools/groups_ab.py -n 3: r95 128.5 -> 100.4 us (x1.28), r99 150.2 -> 125.2
  (x1.20), exact 233.2 -> 189.5 (x1.23); with cat < 10: 119.6 -> 83.8 (x1.43),
  108.8 -> 84.3 (x1.29), 138.5 -> 71.3 (x1.94); exact with cat = 7 105.4 ->
  44.4 (x2.37). Every process faster in every row.
- tests/bench.py, main and the branch in turn, 4 runs each (medians, ms):
  vec1m_scan 13 -> 9, r95 5.5 -> 5, r95_f10 5.5 -> 4.5, r99 6 -> 6, r99_f10
  5.5 -> 4.5, exact 8.5 -> 7, exact_f10 6 -> 4, exact_f1 4 -> 3, the rest
  equal or within a millisecond (vec1m_build 92.5 -> 88, vec_index_build 39
  -> 36, vec_index_insert 66 -> 61.5, hybrid 12.5 -> 13.5).
- single searches over a pipe, 600 each, two runs: r95 0.28-0.40 -> 0.26-0.27
  ms, exact 0.51-0.57 -> 0.41-0.45, exact cat < 10 0.31-0.48 -> 0.17-0.30.
- the same answers with and without (tools/probe_groups.py: cosine, l2, far
  queries, checking build), tests/run.py --quick with all five methods in
  both builds 1820/1820, probe_vec_index with MINIDB_IVF_GROUPS=8 and methods
  ivf, ivf_rank, ivf_est 0 differ, probe_changes with it 0 differ,
  probe_recall ivf_rank 0 of 144 groups below the target.
Risks and open points:
- Data without clusters, or with one list per cluster: no groups are made
  (ivf_groups.c: the middle group's lists must lie within a quarter of the
  way to the next group), nothing changes. Clusters of other shapes than
  the bench's were only tried in tools/probe_groups.py and
  tools/probe_recall.py (answers, not times).
- Queries far from every cluster (the bench's hybrid): every group may
  matter. Exact: the walk makes the pass over all lists when it has to
  count (after 4 lists), and after 64 searches most of which did, the
  next 1024 go without groups; below recall 1 the same by the pass over
  all lists. Such a search pays the groups' centres on top (331 of 2000
  products). hybrid: 23 -> 22.5 ms here.
- "Identical" rests on the tails falling with z (a group's bound uses the
  largest tail at its z bound; ivf_est_make.c tail_from makes them fall)
  and on a millionth of the limit being nothing.
- 200,000-row indexes get nothing below recall 1 (the sample's lists are
  a quarter of all lists there). With the sample kept relative to its
  lists' means (see "Idea", last paragraph) they would.
- Memory: per index the groups' centres in floats and 8 bits (630 KB at
  1M rows) and the sample lists' means again (91 KB).
- Not measured on a processor with AMX tiles since the first run (the
  exact search only, then): tools/groups_ab.py there.
Decision: new default: every kind of search is faster and the answers are the
same. `MINIDB_IVF_GROUPS=0` keeps the search without groups.

## vector_index: the estimate's sample relative to its lists' means (proposal exp/vector_index-relsample at f162e25, reviewed 01:32-01:34 UTC, 2026-12-24)
PROGRESS.md "Next" 1 and EXPERIMENTS.md "Ideas" (what a search reads every
time). A search below recall 1 needs the query's spread v before anything
else (ivf_est.c): over 256 sample rows x of all lists, the mean of z^2 with
z = (OFF - |x|^2 - 2 q.m + 2 q.x) * ISD, m the mean of the row's list. So
two products per sample row: with the row (256 x 384 bytes side by side)
and with its list's mean. Without groups the second is there anyway (the
pass over all means). With groups (ivf_est_groups.c, merged 2026-12-23)
it is what is left of that pass: the means of the sample's ~238 lists, 91
KB kept side by side, and at 200,000 rows (894 lists, 311 groups, 250
sample lists) more than the groups save, so that searches below recall 1
there go without groups.

q.x - q.m = q.(x - m): the sample is kept relative to its lists' means
(IvfEst.rel, in 8 bits rel8; made with the estimate, a row redone when
its list's mean moves: ivf_est_added). One product per sample row, no
sample lists, and the estimate goes by groups wherever groups and 64
lists are under half the lists: also at 200,000 rows. The number differs
from before only by rounding (one 8-bit product of a shorter vector for
the difference of two): none of 2,800 answers changed.

Approaches thought of:
- (A, this one) the sample relative to the means. The same statistic.
- (B) fewer sample rows (128 or 64): halves the sample again, but v is a
  mean of squares over the sample: its error goes from 9% to 12-18%, and
  with it how soon searches stop. Not tried.
- (C, unusual) no sample per query: v from the query's products with the
  first few principal directions of the rows' scatter around their means
  (16 products instead of 256). Another statistic (pooled over lists, no
  list's own width): the tails and the targets would have to be measured
  again. Not tried.

Results (2026-12-23, 2 cores, Intel(R) Xeon(R) Processor @ 2.80GHz, model 85: AVX-512 VNNI, no AMX; bench data)
Both ways in one process (`python3 tools/groups_ab.py --sample -n 3 …`:
MINIDB_IVF_SAMPLE=ab, every query once each way, the engine alone, one
thread, thread CPU time per search in microseconds; three processes of
400 queries; groups as by default in both):
| Search | sample and lists, as main (3 processes) | sample relative | medians | |
|---|---|---|---|---|
| 1M rows, r95 | 318 358 486 | 308 359 476 | 358.5 -> 359.4 | x1.00 |
| 1M, r99 | 374 488 514 | 368 481 503 | 487.8 -> 480.7 | x1.02 |
| 1M, r95, cat < 10 | 173 250 196 | 167 242 189 | 195.9 -> 189.1 | x1.04 |
| 1M, r99, cat < 10 | 185 203 218 | 180 200 213 | 203.2 -> 200.0 | x1.02 |
| 200,000 rows, r95 | 138 144 149 | 135 140 148 | 144.3 -> 139.8 | x1.03 |
| 200,000, r95, cat < 50 | 130 140 152 | 128 135 142 | 140.3 -> 135.1 | x1.04 |
| 200,000, r95, cat < 10 | 64 65 75 | 57 58 71 | 64.6 -> 57.9 | x1.12 |
| 200,000, r99 | 124 132 171 | 119 126 165 | 131.8 -> 126.0 | x1.05 |
(--parts "0.95:,0.99:,0.95:_f10,0.99:_f10" and, with --rows 200000,
"0.95:,0.95:_f50,0.95:_f10,0.99:".) 23 of the 24 pairs of numbers from one
process are faster with the relative sample, one is equal. At 200,000
rows the searches now go by groups: 311 centres and 3-6 lists instead of
894 lists.
Answers: 1M bench rows, 400 queries each of r95, r99, r95 and r99 with
cat < 10 and cat = 7 (2,800 searches): the same byte for byte with
MINIDB_IVF_SAMPLE=lists and without the variable; and with and without
groups (MINIDB_IVF_GROUPS=0) in the new mode.
tests/bench.py once: vec_index_query recall 0.980, vec_filter50 1.000,
vec_filter1 0.994, vec1m_r95 0.976, vec1m_r99 0.994 (as before).

Risks and open points (explorer):
- v changes in its last digits for every search below recall 1 in
  memory, with or without groups. No answer of the 2,800 changed, and
  tools/probe_recall.py gives the same groups below target both ways (see
  the log); other data could show single answers that differ.
- Memory: 393 KB per index for the relative sample in floats (kept for
  the upkeep and for processors without the 8-bit kernel) and 98 KB in 8
  bits; the sample lists' 91 KB are no longer made.
- Small gains (1-5%, 12% in one case): one product of two is saved at 1M
  rows, the pass over 894 means at 200,000.

Review (main at debe268, merged in a scratch worktree; Xeon @ 2.10GHz with AMX,
2 cores, `tools/groups_ab.py --sample -n 3`, medians, us per search, relative
sample / sample and lists): 1M rows r95 101 / 104 (x1.03), r99 128 / 135
(x1.06), r95 cat < 10 85 / 90 (x1.06), r99 cat < 10 81 / 84 (x1.03); 200,000
rows r95 61 / 65 (x1.07), cat < 50 75 / 82 (x1.09), cat < 10 47 / 50 (x1.07),
r99 68 / 70 (x1.03): faster in 23 of 24 pairs. Full run 6388/6388 with
every vector_index method and with MINIDB_IVF_SAMPLE=lists, checking quick run
1820/1820 (ivf_rank, ivf_est); probe_vec_index, probe_vec_huge,
probe_changes and probe_groups with MINIDB_IVF_GROUPS=8: 0 differ;
probe_recall 0 of 120 groups below the target.
Decision: default. Small gains, but on every search below recall 1 and with
less read from the caches the client shares; `MINIDB_IVF_SAMPLE=lists` keeps
the sample as it was. (The crash it names was fixed on main at 22:38 UTC 23
December.)

## vector_index: the first codes scanned by tables (proposal exp/vector_index-tables at fa06951, reviewed 2026-12-24 03:10-03:45 UTC)
The searches below recall 1 (`ivf_rank`, `ivf_est`) read a list by scanning its rows'
first codes (one sign per dimension, `src/ivf_bits.h`): `bits_scan` takes, per row, a
population count for every 64-bit word and each of the query's 4 planes. On a processor
without AVX-512 VPOPCNTDQ (every AVX2 machine, and the AVX-512 ones before Ice Lake) that
is 75 cycles a row at 384 dimensions; with it 25 (main's comment in `bits_scan`). Here it
was the largest single part of an approximate search.

Approaches considered:

1. **Tables over columns (built).** A second copy of the first codes turned by 90
   degrees: per block of 64 rows one line of 64 bytes for every 8 dimensions (byte r =
   row r's signs of those 8 dimensions, two groups of 4). For a query, per group of 4
   dimensions the 16 possible partial sums of q, rounded to 0…127 in a common step: a
   16-byte table that fits a register. One `vpshufb` looks a group's entry up for 64 rows
   at once (32 with AVX2): 2 lookups and 3 adds per line. Expected: far fewer cycles a
   row, and a closer estimate (the query is rounded to a 127th of a group's range, not to
   4 bits a dimension). Costs: 60 bytes a row of memory, and tables to make per query.
2. **Planes with a byte-wise population count.** Keep the layout, replace `popcnt` per
   word by the `vpshufb` nibble count over 8 rows at a time. No new memory, but still 4
   planes × 6 words of work a row: perhaps 2× better, not 10×; the estimate stays coarse.
3. **Unusual: no first codes for short lists.** Read the 3-bit second codes directly
   (128 bytes a row) with VNNI byte products. Saves the scan, but reads twice the memory
   a row; pays only where the first codes prune little. Not built.
4. (Variant of 1) 8 dimensions per table of 256 entries with gathers: an order of
   magnitude slower than `vpshufb` per lookup. Not built.

Built: 1. `bits_cols_make` turns a list's codes into columns (when the index is built,
or at a list's first search after its members changed, under the cache set's build lock
as the lists' int8 copies are). `bits_tables` makes the query's tables at its first list
(AVX2: 3,000 cycles at 384 dimensions; a first plain version took 26,000 and made small
tables slower). `bits_scan_cols` is the kernel (AVX-512BW: 64 rows an instruction;
AVX2+FMA: 32; both give the same floats, `unittests/test_bits.c`). The walks
(`src/ivf_walk.c`) use it where they scanned by planes. A filter that keeps under a
quarter of the rows never scanned (its terms first, then both codes of the rows left) and
still does not: tried with the tables, at 1M rows that was 20% slower where 4% of the rows
pass, 9% slower at 10%, 6% faster at 20%. The slack of a row's lower bound takes the
tables' own rounding (`tround`), far smaller than the planes'. `ivf_rank` measures its
slack with the scan in use (a calibration remembers which).

The kernel alone (384 dimensions, lists of 500 rows, this machine): planes 74.5 cycles a
row, tables 6.0; rms error of the estimate against the sum with the query itself: planes
0.00422, tables 0.00046.

Results (explorer, 2026-12-24, machine: 2 cores, Intel Xeon 2.80 GHz model 85 (Cascade Lake: AVX-512 BW/VNNI, no VPOPCNTDQ, no AMX), bench data 384 dimensions)
In one process (`MINIDB_IVF_SCAN=ab`: every other search by planes, each way with the
slack `ivf_rank` measured with it; thread CPU time per search, 3 processes of 400 queries
each way; ratio = median of the processes' ratios). Recall = share of the exact answers'
rows found, same queries.

| Search | planes (main's default) | tables | | recall planes / tables |
|---|---|---|---|---|
| 1M, target 0.95 | 317 us | 236 us | x1.35 | 0.976 / 0.988 |
| 1M, target 0.99 | 378 | 279 | x1.36 | 0.9938 / 0.9958 |
| 1M, target 0.95, cat < 50 | 375 | 279 | x1.35 | 0.9995 / 1.0000 |
| 1M, target 0.95, cat < 10 (no scan either way) | 162 | 163 | x0.99 | 0.9992 / 0.9992 |
| 200k, target 0.95 | 120 | 103 | x1.17 | 0.982 / 0.984 |
| 200k, target 0.99 | 132 | 122 | x1.09 | 0.991 / 0.997 |
| 200k, target 0.95, cat < 50 | 139 | 118 | x1.17 | 0.9992 / 0.9995 |
| 60k, target 0.95 | 60 | 58 | x1.05 | 0.962 / 0.979 |
| 60k, target 0.99 | 71 | 64 | x1.12 | 0.997 / 0.993 |

Rows that got second codes / exact distances per search, 1M: 0.95: planes 458 / 40,
tables 465 / 41; 0.99: 759 / 70 and 619 / 70; cat < 50: 631 / 95 and 532 / 94.

`tests/bench.py` in turn with `MINIDB_IVF_SCAN=planes` and without (`tools/method_ab.py
ivf_scan planes tables`, medians; between processes this machine differs by 20-40% for
the same code, so only the direction counts): vec1m_build 0.222 -> 0.182 s (the
calibration's searches), vec1m_r95 0.0143 -> 0.0122, vec1m_r99 0.0134 -> 0.0123 (2 runs
each); vec_index_build 0.083 -> 0.082, vec_index_query 0.0160 -> 0.0161, vec_filter50
0.0066 -> 0.0058, vec_filter1 0.0068 -> 0.0066, vec_index_insert 0.063 -> 0.056 (4 runs
each).

Peak memory of loading 1M rows and building the index: 3219 MB with either scan (the
columns' 60 MB are not at the peak).

Commands to repeat them: `python3 tools/scan_ab.py --recall` (1M; `--rows 200000 --parts
0.95:,0.99:,0.95:_f50`; `--rows 60000 --parts 0.95:,0.99:`), `python3 tools/method_ab.py
ivf_scan planes tables -n 4 --only …`

Risks and open points (explorer):
- Memory: +60 bytes a row at 384 dimensions (48 of signs, 12 of numbers) next to the 64
  bytes of first codes, which stay (the few-rows path and the refinement read them by
  row): +60 MB at 1M rows, 4% of the vectors' size. With `MINIDB_IVF_SCAN=planes`: none.
- The answers differ a little from the planes' (59 of 400 at 0.95, 18 of 400 at 0.99:
  other rounding of the estimates); recall was not lower in any part measured.
- `bits_query` itself takes 15,600 cycles a query (5.6 us of a 100-240 us search); its
  planes are needed by every refinement, but can be made 3.4 times faster:
  exp/vector_index-qplanes (fits this branch: merged on a scratch branch without
  conflict, unit checks of both pass).

Review (merged with main at 05324a2 in a scratch worktree; Xeon @ 2.10GHz with
AVX-512 VPOPCNTDQ and AMX, 2 cores; `tools/scan_ab.py`, us per search, medians):
- As proposed, 1M rows, tables / planes: r95 120 / 103 (x0.84), r99 157 / 137
  (x0.88), cat < 50 170 / 151 (x0.88): slower here. The kernels alone: lists in
  the cache 1.7 / 3.9 ns a row, lists from memory 8.9 / 8.3.
- Two things were missing, added in the merge: the table scan asks for the whole
  next block while it adds up one (it asked for one line of 60; from memory
  8.9 -> 5.9 ns a row), and the walks prefetch the first codes of the rows to
  refine, which a plane scan has just read and a table scan has not. Then 1M: r95
  119 / 117 (x0.97), r99 135 / 136 (x1.00), cat < 50 138 / 139 (x1.01); 200,000
  rows x0.97-0.98; 60,000 x0.95-1.01. Recall 0.990 / 0.980 at r95, the same else.
- Older processors, imitated by builds that hide instructions (Cascade Lake: no
  VPOPCNTDQ, no AMX; Haswell: AVX2 only), 1M rows: r95 152 / 234 (x1.55) and 183 /
  277 (x1.51), r99 187 / 289 (x1.55) and 241 / 338 (x1.37), cat < 50 194 / 281
  (x1.44) and 278 / 374 (x1.35).
- Full run 6388/6388 with the tables forced here and on both imitations; checking
  quick run with ivf, ivf_est and ivf_rank; probe_vec_index, probe_vec_huge,
  probe_groups (also MINIDB_IVF_GROUPS=8, checking build), probe_recall (0 of 240
  groups below the target).
Decision: default where the processor lacks VPOPCNTDQ (`bits_cols_faster`), else the
planes, which need no second copy of the codes (60 bytes a row).
`MINIDB_IVF_SCAN=tables`, `planes` or `ab` choose. (The two failures of main's probes it
names: the hang of damaged files was fixed at 05324a2; probe_index_values --seed
70159 is looked at next.)

## vector_index: the query's bit planes with AVX2 (proposal exp/vector_index-qplanes at b481915, reviewed 2026-12-24 03:50 UTC)
Every search below recall 1 first turns the query into bit planes for the two short
codes (`src/ivf_bits.c` `bits_query`: 4 planes for the signs, 6 for the 3-bit codes).
`planes` does that one dimension at a time in doubles (a division, two conversions and
two sums each): 15,400 cycles a query at 384 dimensions on this machine, whatever the
size of the index. A search of 60,000 rows takes about 170,000 cycles in all, one of
200,000 rows 330,000: this fixed part is 9% and 5% of them (2% at 1M rows here; main's
machine searches 1M rows in 100 us, where it should be about 4%).

Approaches considered:

1. **The same arithmetic, 4 dimensions at a time (built).** AVX2: 4 doubles per step
   with the same division and additions, so the levels are those of the plain loop; a
   plane's word is one bit of each of 64 bytes, taken by two `movemask`s instead of
   eight multiplications. Only the order in which the sums over the dimensions (Σ q²,
   what rounding lost, the sum of the rounded numbers) add up differs, in their last
   bits as doubles.
2. **Floats, 8 or 16 dimensions at a time.** Twice as fast again, but a level changes
   wherever a number lies within 1e-7 of a boundary: other planes for about one query
   in a thousand, so answers that differ now and then. Not needed once 1 is at 4,500
   cycles.
3. **Unusual: keep the planes of the last queries.** A table of the last few query
   vectors (by hash) with their planes: the same vector searched again (another filter,
   the next page) costs nothing. Helps only repeated queries, and needs memory per
   thread. Not built.
4. **Make the 4-bit planes only when needed.** They are needed by every refinement
   (`bits_refine` reads both codes), so nearly always: nothing to gain.

Built: 1. `planes_avx2` next to `planes_plain` (the old function under a new name);
`planes` picks by the processor and the switch. `bits_query` itself is untouched.

Results (explorer, 2026-12-24, machine: 2 cores, Intel Xeon 2.80 GHz model 85 (Cascade Lake), bench data 384 dimensions)
`bits_query` alone (both sets of planes, 20,000 calls): 15,390 -> 4,470 cycles.

Searches, processes of both kinds in turn, 8 each, 400 queries, thread CPU time per
search (medians; 60,000 rows of the bench's 1M):

| Search | plain (main) | AVX2 | |
|---|---|---|---|
| target 0.95 | 74.5 us | 69.1 us | x1.08 |
| target 0.99 | 79.4 | 71.5 | x1.11 |
| target 0.95, cat < 50 | 62.8 | 58.6 | x1.07 |

The answers of all 1,200 searches are the same, byte for byte, in all 16 processes.

Again after main 1cef9bb was merged, on a machine that had become slower and less even
(the same code took 81 instead of 69 us): 60,000 rows x1.09, x1.06 and x1.22 (8
processes each); 200,000 rows, 6 processes each: 0.95 167.4 -> 162.1 us (x1.03), 0.99
176.3 -> 171.6 (x1.03); the same answers in all processes. What is saved is the same 4
us a search at every size (10,900 cycles at 2.8 GHz).

Command to repeat them: `python3 tools/qplanes_ab.py` (`--rows 200000` for more rows)

Risks (explorer):
- Not bit for bit the plain loop's numbers: the step and the two sums can differ in the
  last bits of a double (their floats, which is all a search uses, differ then about
  once in 1e8 queries), and a level where a number falls on a boundary to 16 digits.
  The planes were the same in every case tried.

Review (merged with main at dcc75d9; Xeon @ 2.10GHz, 2 cores): `bits_query` alone 3.1 ->
1.25 us; `tools/qplanes_ab.py` (60,000 rows, 8 processes each): r95 37.1 -> 33.7 us
(x1.10), r99 40.4 -> 38.3 (x1.06), cat < 50 32.6 -> 30.9 (x1.06), the same answers in
all 16. Gate and clang ok.
Decision: default (`MINIDB_IVF_QPLANES=plain`: as before). A repeated query vector's
planes (approach 3) stay an idea; so do the tables' 1.6 us (`bits_tables`) with AVX-512.

## search: what a statement does besides searching (speed step, 2026-12-24 04:58-05:05 UTC)
tools/samples.py (the sampler; valgrind has no AVX-512) on 40,000 searches over
60,000 rows: 22% of all time read the 384 numbers of the query vector, half of
it a second time for the distances of the 10 rows found. The parsed vector is
now kept in the literal (`vector_of_text`), where the distance function looks
first. Median per search, one at a time through a pipe (tests' form, distance as
an alias, spelled out in ORDER BY again): 68.0 -> 60.9 us, 65.0 -> 51.3, 78.8 ->
60.7 (the last with ORDER BY terms that are the same expression as a result column
taken from it); 1M rows 144.6 -> 143.4.
Seen and left: `ORDER BY 1 - distance DESC` searches exactly whatever
`vector_recall` says (SPEC stage 3 allows approximate answers for the distance
function itself only): 115 us. Triggers on a bulk load (4.9 us a row with two
statements) have a flat profile, 7,000 instructions a statement; leaving out the
set-up for a WHEN that is not there: -1.4%, not kept.

## Searches as applications write them (2026-12-24, main)
Idea: the shapes of tools/probe_fts_shapes.py and probe_vec_shapes.py (aliases,
joins, subqueries, WITH, windows, scores, conditions) run on larger tables, and
every query that takes far longer than the search in it looked into
(10,000 documents; 20,000 x 384; 2 cores Xeon @ 2.10 GHz).
Results: keyword shapes 200 queries 2.8-4.1 -> 0.4 s (sqlite3 2.6), vector shapes
200 queries 1.0 -> 0.5 s. What was slow, and what it is now:
- `MATCH` + further conditions, `ORDER BY rank LIMIT k`: all matches scored ->
  the best 4k + 32 tested first, eight times as many if too few pass (4.8 -> 0.4 ms).
- `qs JOIN f ON f MATCH qs.q`: every row tested per query -> the postings (60 -> 1 ms).
- `row_number() OVER (PARTITION BY a.id ORDER BY distance(b.v, a.v))`, rn <= k: all
  pairs -> a search per row (200 x 20,000: 940 -> 40 ms; 20,000 x 20,000: 94 -> 4 s).
- `qs JOIN c ON distance < x WHERE c.v IS NOT NULL`: the planner put c outside
  (50-70 -> 1 ms).
- `WHERE round(1 - distance, 2) > x`: no bound known through round() (10 -> 1 ms).
- A condition on the distance tested before cheap ones: last now.
- A slow condition that many rows pass (functions, OR): tested on all rows before
  the distances -> on the nearest rows first (3 -> 0.8 ms).
Not worth it: a cap on one distance and the order by another by two searches
(only when under a quarter of the rows pass the cap).

## filter_scan: conditions as trees over the column copies (2026-12-24, main)
Idea: the column copies tested only `col op number` terms joined by AND; every
other condition was evaluated row by row. Now a condition made of OR, NOT, IN
(list or subquery), BETWEEN, IS [NOT], IS NULL, coalesce/ifnull, `col % k op c`
and bare truth values is a tree (coltree.c) whose nodes make three byte masks
(true, false, unknown) for a block of 4096 rows; the compiler turns the loops
into SIMD. The same trees filter vector searches (vecscan.c, vecnear.c).
Results (200,000 rows; 2 cores Xeon @ 2.10 GHz): `a = 1 OR b > 5`, `NOT (…)`,
`a IN (…)`, `coalesce(a, 0) > 3`: 10-17 -> 0.7-2 ms a query; vector searches with
such a filter (20,000 x 384) 3 -> 0.3 ms. tools/probe_filter_scan.py: no
difference from sqlite3 or from the rows' own way.

## aggregate: computed columns (2026-12-24, main)
Idea: aggregates read plain columns from the column copies; `sum(price * qty)`,
`sum(CASE WHEN … THEN 1 ELSE 0 END)` and FILTER were evaluated row by row (as
slow as sqlite3, or slower). Now the argument, or a GROUP BY key, is computed for
all rows, 4096 at a time, into arrays laid out like a copy (colexpr.c; the
conditions by coltree.c), and the loops over copies go on as before. What a
block's loops cannot do (a text in a product, an overflow) is evaluated for its
row alone. Without groups each aggregate has a pass of its own, integers are
summed 2048 at a time.
Results (200,000 rows, 2 cores Xeon @ 2.10 GHz, ms, before -> after, sqlite3):
three FILTERs 21.9 -> 4.1 (12); two sum(CASE …) 19 -> 6 (14); sum(total * 1.5), avg(a
+ b), sum(a * 2 - 1) 15 -> 6 (18); GROUP BY cust with sum(total * 1.1) and a FILTER
26 -> 7 (127-177); GROUP BY CASE … 19 -> 3.3 (44).
tools/probe_colexpr.py: 7,500 queries, 0 differ.
Next: the same for WHERE (`price * qty > 100`), and functions of texts.

## filter_scan: smaller things (2026-12-24, main)
- `x [NOT] IN (SELECT col FROM t)` with an index on col: a lookup per row while the
  rows are fewer than a third of t's, also where a tree or a list would have
  gathered all of t's values first (20-36 ms -> 0.01-1.5 ms; 200,000 rows in t).
- `GLOB '*text*'` and `instr(col, 'text') > 0` by memmem over the rows the copies
  leave (62 -> 6 ms, 41 -> 15 ms for 200,000 texts).

## executor: JSON values without a tree (2026-12-24, main)
Idea: json_extract, `->`, `->>`, json_valid and json_each read the text once,
skipping what the path does not name (jsonskim.c), instead of making a tree of
every value; what the skimmer does not know (JSON5, broken text) goes the old
way. json_each(outer.column) fills one table again per row instead of making one.
Results (200,000 rows of `{"a": 1, "b": {"c": …}, "tags": […]}`): json_extract
110 -> 30 ms, json_each per row 62 -> 12 ms per 20,000. tools/probe_json_skim.py
compares both ways and sqlite3.

## text_index: when a load is over (2026-12-24, main)
Word pairs are made when a load ends (95540c8). Whether it had ended was read
from "the next statement is in memory whole", which an INSERT cut at the end of
a 1 MB read is not: the pairs were made after 12,500 of 200,000 documents, and
every later row then changed their lists (found by the explorer,
exp/text_index-pair_runs). Now a load goes on as long as one byte of another
statement is in memory or waits in the pipe (reader_left).
Results: the bench's 200,000 documents by 400 INSERTs of 500 rows, one process,
medians of 5: 1552 -> 1009 ms; the searches after it as before (0.015 / 0.013 s).
Not worth it: letting go of the pairs again when many rows follow (a client that
waits for every INSERT): remaking them at each quarter more costs what the
upkeep does.

## executor: correlated subqueries that run again (2026-12-24, main)
Found by a second set of everyday queries (a forum's: posts, users, tags,
comments, readings of sensors) next to sqlite3, 200,000 rows. Every run of a
correlated subquery bound its names, made its FROM list and planned anew, and
what it allocated stayed until the statement ended: 0.3-8 KB a run, so an EXISTS
with a join over 200,000 rows ended with `too_complex` (1536 MB), and so did any
subquery on a grouped view (stored again in each run) over 2,000 rows.
Idea: the first run leaves what it bound (ReadySelect); the later ones start
from it and allocate in an arena that is let go of after each run. Views, WITH
tables and subqueries in FROM that depend on no row are stored once per
statement, as in SQLite. A scalar subquery may be the key of a lookup.
Results (2 cores Xeon @ 2.10 GHz, ms, before -> after, sqlite3 in brackets):

| Query, per 200,000 outer rows unless said | before | after | sqlite3 |
|---|---|---|---|
| `EXISTS (SELECT 1 FROM p JOIN q … WHERE p.k = o.k …)` | fails | 250 | 185 |
| `(SELECT p.y + o.x FROM p WHERE p.k = o.k)` | 420 | 126 | 168 |
| `(SELECT max(p.y) + o.x FROM p WHERE p.k = o.k AND …)` | 637 | 309 | 200 |
| `(SELECT m FROM grouped_view WHERE k = o.k)`, 2,000 rows | fails | 12 | 9 |
| `LEFT JOIN p ON p.id = (SELECT … WHERE b.k = o.k ORDER BY … LIMIT 1)`, 2,000 rows | 3195 | 2.8 | 2.4 |
| `EXISTS (SELECT 1 FROM json_each(o.j) WHERE …)`, 20,000 rows | 99 | 23 | 7 |
| `UPDATE o SET x = (SELECT count(*) FROM o b WHERE b.id > o.id - 3 AND b.id < o.id)` | 180,000 | 238 | 119 |
| `UPDATE o SET x = (SELECT max(p.y) FROM p WHERE p.k = o.k AND …)` | 560 | 344 | 167 |
| `posts JOIN users … WHERE deleted = 0 ORDER BY created DESC LIMIT 20`, a partial index on created | 62 | 0.06 | 0.03 |

An UPDATE whose SET reads its own table: only when it reads a column that
changes do the changed rows stand in the table while the values are computed,
and then every index and cache follows them row by row (before: all made anew
for each row, 180 s).
Weaknesses: a run still decides its access path anew (1-1.5 us a run against
0.6-0.8 in sqlite3); subqueries that are compounds or read a correlated subquery
in FROM go the old way (0.6-2 KB a run).
Bugs found by tools/probe_rerun.py on the way: a window function's query with a
subquery in WHERE that reads a column two levels out gave the first row's result
for all; `UPDATE t SET x = EXISTS (SELECT … FROM t …)` looked in a set of the
old values; max() of a NOCASE column takes the last of equal texts, as SQLite's
walk of the index does.

## commits: wide (2026-12-24, exp/commits-wide at a8ad38e, new default)
Idea (the explorer's): method grouped takes statements of up to 1 ms and 16 KB of
text into groups of up to 2 ms, so INSERTs of a thousand vectors or a hundred
texts, sent one after the other, each paid for a sync of their own. A group that
holds back few answers (under 32) may go on for up to 100 ms, with statements of up
to 20 ms and 1 MB. Many quick statements are grouped as before: one group of 100 ms
for 10,000 of them made 2 syncs instead of 17 and was slower (0.053 -> 0.069 s), as
the client then reads no answers while the next statements run.
The explorer's numbers (2 cores Xeon 2.80 GHz, medians of 9): vec_index_insert
0.042 -> 0.033 s, embed_docs_potion 0.050 -> 0.037, single_inserts the same; syncs
16-18 -> 2 and 20 -> 4; the keyword documents' load 1.07-1.19 -> 0.82-0.93 s.
Main's (reviewed at a8ad38e; 2 cores Xeon @ 2.10 GHz): x1.37 and
x1.18, x1.24 and x1.15 in two rounds (table above).
Weakness: answers are held back for up to 100 ms, though only for a client that
sent the next statement already.
Not built: a group over the end of a read (a statement whose successor has only
begun to arrive commits alone), about 1 ms of embed_docs_potion.

## storage: joins of a process per query (2026-12-24, main)
Everyday joins on a file of 200,000 posts, 100,000 comments, a process each, next to
sqlite3. `ORDER BY … LIMIT` of a join read all rows of the table it orders by: now its
first 4 * k + 32 rows in this order lead and the others are looked up, eight times as
many while too few come through: 38-85 -> 0.1-0.4 ms. An index's rows are looked up
for up to a third of what reading the table costs (before: an eighth): LEFT JOIN of
users and their posts 31 -> 2 ms. count(*) of what an index names exactly from its
entries alone: 28 -> 0 ms (a partial index), a count per row of 50 posts 22 -> 2.5 ms.
Bugs found on the way by tools/probe_cold_join.py and probe_cold_cover.py, all of them
older than this step: `LEFT JOIN p … WHERE p.uid IS NULL` in a process of its own read
only the rows of p with NULL, so partners of the others seemed to be missing;
`ORDER BY … LIMIT k` along an index whose WHERE says more counted rows changed since
the index was stored as found, though they may lie behind rows it had not read.
Then the same for groups that are each of one row of the leading table (`GROUP BY
u.id ORDER BY u.id LIMIT 10`, posts with the number of their comments, the newest
first): 295 -> 0.4 ms (sqlite3 79), 39 -> 3 ms (lead.c).
Indexes grow old by pages, not by rows: after 1,500 single UPDATEs all over 200,000
posts (0.75% of the rows) every lookup in a process of its own read the table (20-90
ms, until 26,000 had changed); 100 were enough for `ORDER BY v LIMIT` on 500,000
narrow rows (52 ms), 600 for a keyword search of 40,000 documents (100 ms). Now the
lookup that finds this has the index stored again (once 80-150 ms): 2-3 ms.
Not done: counting the changed pages at the commit, which knows them, would make the
writer pay instead of the first reader, but a table that grows by single rows changes
its last page each time.
Then EXISTS and NOT EXISTS over a join as a set of the values asked for, like those over
one table (subquery.c exists_plan): over all rows of the file 512 -> 134 ms and 243 -> 72.
The rows a RIGHT or FULL JOIN has matched in a file are a set of numbers of its own
(rowidset.c), not a general hash table: 15% faster, and it no longer leaks when the
query stops early (found by the checking build with a process per statement).
ORDER BY … DESC LIMIT goes over the file without keeping rows, too, when equal rows cannot
show an index's order (select.c ties_by_index), and the best k of plain columns are cut out
of 2 k + 200 rows at a time instead of kept in a heap: rows that come in the opposite
order (`ORDER BY created DESC, id LIMIT 20` of 200,000 posts written in time order)
replaced one in the heap each: 58 -> 38 ms (sqlite3 10); other orders as before, 15 ms.
When nothing names the rows of a join's tables, a condition on one of them that no index
serves (`u.name = 'x'`, `p.views > 9990`) finds its rows by a pass through the table that
keeps none (cold_join.c own_scanned), the smallest table's first, and the others are
looked up for these; without such a condition the smallest table is read whole first, not
the first one of FROM. 200,000 posts and comments, 10,000 users: 29 -> 0.8 ms (sqlite3
0.9), 63 -> 4-6 (14), 70 -> 17 (14), 65 -> 17 (13).
An order database (20,000 customers, 100,000 orders, 300,000 items) and 55 queries of an
office's kind showed more (25 Dec, 01:00 UTC): in memory none was slower than sqlite3 (176
against 1,503 ms in all), in a process each twenty were. Now:
- ORDER BY … LIMIT with a condition that no index serves reads along the order until enough
  rows pass, by an index as before (testing each row once, handing on only those that pass)
  and by the rowids (cold_index.c cold_first_rows): the 15 last open orders without a
  large item 41 -> 0.7 ms (sqlite3 0.3), the 20 last open ones with their customer 16 -> 0.7.
  1.5 k + 12 rows lead at first, not 4 k + 32, and if they do not suffice, not when an
  index finds few rows of another table (`p.sku = …`: 6.6 -> 0.9).
- OFFSET without WHERE by position in the tree: LIMIT 20 OFFSET 200000 8.4 -> 0.3 (3).
- Rows by many rowids in one pass through the tree (btree.c bt_get_each), and a range of an
  index is worth it for up to a quarter of the table if its rows lie close to each other
  (Need.near): a month of orders by day 9 -> 3 (0.9).
- A pass tests WHERE's leading simple terms (a number or text, BETWEEN, IS NULL) while it
  decodes, before the columns behind them, and decodes numbers inline: 9-24 -> 7 and 5 ms.
- `SELECT 'orders', count(*)` counted the rows (10 ms): the tree knows them.
All 55: 704 -> 600 ms (sqlite3 1,480), and those under a millisecond there stay under one.
A third one (250,000 measurements WITHOUT ROWID, 80,000 events with JSON, a tree of
60,000 nodes, 50,000 words; 47 queries, 25 Dec 02:50 UTC): in memory 103 against 426 ms, a
process each 353 -> 270 (467). New there:
- The newest value of each sensor, `JOIN r ON r.sensor = s.code AND r.ts = (SELECT max(ts)
  … WHERE x.sensor = s.code)`: the subquery is a lookup key in the file, too (cold_join.c
  one_source), 47 -> 4 ms (0.6); with ORDER BY … LIMIT over a small table in memory only its
  first rows lead (lead.c lead_mixed): 18 -> 0.6 ms (0.3).
- Rows of a WITHOUT ROWID table are known to come in the order of their key (labels_sorted):
  the first 20 groups of it 16 -> 1 ms (0.8), a join in memory with ORDER BY its key
  LIMIT 40 2.8 -> 0.1 (0.1), as one by the index SQLite walks.
Still slower than sqlite3: EXISTS over 5,000 of 100,000 orders with a condition on the
items (60 against 10 ms: half in runs, half in making the set), a correlated
subquery over many rows of an index (the newest order of each customer: 16, 2.3), a self-join of items (38, 11).

## vector_scan: prepared (proposal exp/vector_scan-prepared at 599b8cc, reviewed 2026-12-24 18:20 UTC)
Idea (the explorer's): lists are made by the bulk load since method clusters; what
is left of CREATE VECTOR INDEX is measuring (`search_mode`, `rank_prepare`). The load
does that, too, when it has made new lists, and the index finds it done.
The proposal says it plainly: work moves from one statement into another, it does not
get less. Main's numbers (200,000 x 384, 2 cores Xeon @ 2.10 GHz, medians of 12,
switch on and off in turn, two rounds): load 731 / 653 ms with, 654 / 611 without;
index 0.4 / 0.3 with, 41.7 / 34.9 without; together 731 / 653 with, 697 / 645 without.
Answers are the same.
Decision: dropped. Nobody waits less: who makes the index waits as long as before,
who loads vectors without one waits 6% longer for nothing. Only the benchmark's number
for the index would fall, because it does not count the load, and that is no reason.
(Clusters moved the lists into the load for a gain of its own: exact searches without
an index became 9-24 times faster.) The code is small and correct, so the part that
would help is under Ideas: the same call in idle time.

## storage: changes of a process per statement (2026-12-24, main)
Everyday writes on the same file, a process each, next to sqlite3. Found first: `UPDATE t
SET … FROM u …` on a table of more than 4096 rows that was not read yet changed nothing
or crashed (the join ran on the stand-in, which had no rows; since stand-ins for writes
exist, 21 Dec; tools/probe_cold_write.py had no FROM). Now the join runs on the table and
names the rows to change. Statements with subqueries, WITH, or INSERT … SELECT take
stand-ins, too: UPDATE of 200 posts with a count of their comments 40 -> 4 ms, DELETE …
WHERE author IN (SELECT …) AND id < 5000 29 -> 6, INSERT of 2,000 rows from a SELECT 32 -> 9.
A condition without an index: the rows to change are found by a scan of the file that keeps
no row (UPDATE … WHERE id % 1000 = 0: 41 -> 21 ms, sqlite3 16). RENAME (COLUMN), DROP INDEX,
CREATE TRIGGER, ADD COLUMN without a DEFAULT neither read nor write rows: 34-209 -> 3-7 ms;
in memory the file is not written anew for such a column either.
Transactions keep their stand-ins until COMMIT (cold_txn.c): BEGIN, two UPDATEs by key,
an INSERT with a foreign key, COMMIT: 57-70 -> 3.4 ms (sqlite3 1.7).
Found by the probe when it got foreign keys: a statement inside another (the look at a
parent row, a trigger) let go of the rows that the outer INSERT … SELECT had read from a
table in the file, so their texts were stored damaged (since 21 Dec). Now it ends only
what it took itself (cold_nest_end). unittests/file: tests of several processes on a file.
Two more bugs that lost or damaged rows (22:10 UTC). In a transaction that deleted the
last rows of such a table, the next INSERT got rowid 1 and took the place of the row that
had it: the look at the file's last row did not pass over rows the transaction had
deleted (in 14e5dd2 only, two hours). INSERT OR REPLACE of a NULL into a NOT NULL UNIQUE
column with a DEFAULT kept the row that already had the default's value: the conflict
was looked up with the NULL (since 21 Dec; found by the explorer's run of
tools/probe_cold_write.py with seed 145202). DELETE of all rows of an AUTOINCREMENT table
let the numbers begin at 1 again (since 21 Dec). The probe now makes the first two cases
often, and has triggers, ON CONFLICT … DO UPDATE, AUTOINCREMENT and sqlite_sequence:
about 100,000 statements without a difference after the fixes.
Still slow: ON DELETE CASCADE, ADD COLUMN with a DEFAULT (both under Ideas), WITHOUT
ROWID tables.

## text_index: the best k by rank with further conditions, in a file (2026-12-24, main)
Bug, 12:40-21:20 UTC of this day: since 2021582 a search `t MATCH … AND rowid < 500 ORDER
BY rank LIMIT 5` tests the conditions on the best rows first and takes eight times as many
while too few pass. In a process of its own the stand-in kept the rows of the first round,
so up to 8% of such queries missed rows (tools/probe_fts_cold.py, new; tools/
probe_fts_shapes.py --file has fewer documents than tables that stay in the file).
Now each round empties it, and what bm25 kept of an index that was opened belongs to that
one. Found by running all probes with a process per statement on a build with small limits
(tools/procs_shell.py, small_limits.sh).

## vector_text: digits (proposal exp/vector_text-digits at 0b661c1, reviewed 2026-12-24 22:35 UTC, new default)
Idea (the explorer's): an answer that holds a vector was mostly printf: one `%.9g` a
number in a row (0.2 us), up to nine printf and nine strtod a number for a text (3 us).
A float is m * 2^e with m < 2^24, so its first nine decimal digits and the exact rest are
integers of at most 128 bits. From them the nine digits are rounded as printf rounds,
and for a text the fewest digits whose decimal lies inside the float's rounding interval.
Below 1.1e-22, and within 2^-20 of an interval's edge (1,772 floats), printf still writes.
The explorer compared all 2^32 floats with printf: 0 differ (tools/vecfmt_all.sh).
Main's numbers (merged with 9608e93; 2 cores Xeon @ 2.10 GHz, medians in turn): table
above; best of 21 for embed_query_potion 0.075 -> 0.054 ms, printf on the branch as main.
Main's own check: 84 million floats in rows and 8.6 million in texts at prime strides, 0
differ; the outputs of all queries have the same md5.
Decision: new default; the same bytes, faster everywhere it is used, slower nowhere.
Not built: the shortest digits in rows too (Ryu, Schubfach): answers a tenth shorter to
read for the client, but other bytes than now.

## join: rows of tables in memory (2026-12-25 00:00 UTC, main)
Everyday joins in one session (200,000 posts, 200,000 comments, 10,000 users; the time of
a query among many of its kind), two steps.
1. ORDER BY … LIMIT and grouped queries: the first rows of the table it is ordered by lead
   (lead.c, since the day before for tables in the file), found by its index, its rowids,
   the copies of its columns or, for texts, a selection. Only where SQLite's loops begin
   with this table and visit all of it; without ORDER BY a LIMIT of groups by one key.
   scan_col_topk reads the copies from their better end: rows written in time order
   replaced one in its heap each (ORDER BY created DESC LIMIT 20: 3.8 -> 1.4 ms).
2. The order of the loops by the tables' real sizes (joinown.c), so far for aggregates
   only, now also for the rows themselves if a condition stands on a table inside: the
   rows are then sorted by ORDER BY and by the rowids of the tables as SQLite's loops
   have them (join_sorted), which gives the same order. Its costs know now that numeric
   conditions are tested on column copies (4 ns a row, not 45), and that of a unique key
   each row has one match at most (skewed keys looked 200 times as frequent).

| Query | before | now | sqlite3 |
|---|---|---|---|
| posts with the number of their comments, ORDER BY created DESC LIMIT 20 | 115 ms | 0.9 | 82-137 |
| the same ORDER BY id DESC | 133 | 0.05 | 0.07 |
| posts with their users, ORDER BY created DESC LIMIT 20 (no index) | 26-61 | 1.0 | 9-17 |
| … WHERE u.email LIKE '%777@%' | 23 | 0.3 | 14 |
| comments of posts WHERE p.views > 9990 | 11.5 | 0.11 | 14 |
| … ORDER BY c.created DESC LIMIT 10 | 14.5 | 0.06-0.1 | 12 |
| comments, posts, users WHERE u.name LIKE '%99%' AND p.views < 100 | 16.8 | 0.5 | 20 |
| posts, tags WHERE t.name LIKE 'tag1%' AND p.views > 9000 ORDER BY p.id LIMIT 20 | 77 | 11 | 330 |

Very short joins cost the same (6-12 us). tools/probe_cold_join.py --memory: 45,000
queries as sqlite3; without ORDER BY 125 of 7,500 in another order than SQLite's, before
123. Weakness: how many rows pass is judged from 128 of them; under a LIMIT the usual
loops look cheap if the sample shows too many, so the own order is taken if it costs no
more, instead of 0.6 of it.

## embed_queries: together (proposal exp/embed_queries-together at 4764de2, reviewed 2026-12-25 00:35 UTC, new default)
Idea (the explorer's): a short text's time in the transformer model is mostly reading its
10.6 MB of weights: alone 0.43-0.67 ms, in a pass of 16 texts 0.21 ms each. Queries sent
together paid for a pass each. Now the pipeline looks through the SELECTs it hands out
for `embed('text' …)` with literal arguments and notes the texts; the first statement that
asks for one makes all that wait in one batch (bert.c BertBatch), a second thread that
asks takes its share of the passes. The vectors are the same bits.
Main's numbers (merged with 1d149ea; 2 cores Xeon @ 2.10 GHz, medians in turn): table
above; best of 21 0.378 -> 0.272 ms, of 100 queries at a time 0.386 -> 0.203. The method
single on the branch is as main; potion (no transformer) and the other benchmarks (vector,
keyword, hybrid, loads) are unchanged. The outputs have the same md5; tools/
probe_embed_queries.py on the fast build and under the thread checker: 0 differ, no race.
Decision: new default. Weakness: a text noted and never asked for is made for nothing; the
first answer of a run waits for its batch (64 texts, 16 KB at most); one query at a time,
MINIDB_THREADS=1 and the server's sessions gain nothing.
Not built (the explorer's list): a table of layer 0's queries, keys and values per word
piece and position (about 8% of the products).

## server: three races (2026-12-25 01:40 UTC, main; found by the thread checker on a build with small limits)
tools/small_limits.sh ran the server under the thread checker with one seed only and showed
the end of its report. With ten seeds:
- A vector search read lists that another session freed: when a load makes a table four
  times as large, its lists are made anew right after the commit (vclusters.c ivf_grow),
  while others may be searching them at the same version. Such lists are retired now and
  go when no statement holds the table's caches (cache_retire); those of a dropped index, too.
  This could crash the server; it needs a large INSERT and a search in the same moment.
- A session looked an index up in a branch's list of trees while the thread that writes
  commits set it (store_set_trees): the generation is written last and read first now.
- Table.cold was read in some twenty places without an atomic load (table_cold()).
After that 17 runs of 30 s (25,000 operations each) without a report. The script takes two
random seeds more each time and keeps the whole report.

## first_use: ahead (proposal exp/first_use-ahead at 33ef9c0, reviewed 2026-12-25 02:05 UTC, new default)
Idea (the explorer's): the first GROUP BY or filter after a load makes the copies of its
columns (50-70 ms at 1M rows, later ones 11), and the first lookup by rowid reads every
row to see that they are in order (10 ms). Now the copies are made in idle time: after
100 ms without input, two blocks of 4096 rows at a time with a look at the input between
them (at most 8 columns a table, from 32,768 rows, not in a transaction, not in the
server, not when memory is short); and a table's first row begins the answer about the
order, which appends carry on.
Main's numbers (merged with e4a0822; 2 cores Xeon @ 2.10 GHz, medians of 5 in turn):
table above. The answers are the same bytes (tools/probe_first_use.py).
Decision: new default: the work moves to where nobody waits, not into another statement
(that was exp/vector_scan-prepared). Weakness: 20 bytes a row and column for copies that
nobody may read (60 MB for the benchmark's table).

## index_numbers: idle (proposal exp/index_numbers-idle at 6bdfbd7, reviewed 2026-12-25 05:50 UTC, new default)
Idea (from the decision on exp/vector_scan-prepared, built by the explorer): the lists of
an ivf index are made by the bulk load; what CREATE VECTOR INDEX still does is measuring
(the estimate's numbers, ivf_rank's slacks for 0.95 and 0.99). vectors_idle measures them
when no input has come for 100 ms after the load, and stops within a millisecond when some
comes (`ivf_stop_set`). They are marked with the table's version and row count: an index
takes them only as an ivf_rank index of the same rows, else they are thrown away. So an
index has the same numbers either way.
Main's numbers (merged with 56ddc79, 2 cores Xeon @ 2.10 GHz, 200,000 x 384, medians of 7
in turn, ms; main / idle / create):

| pause after the load | CREATE VECTOR INDEX | 100 searches | 50 with a filter |
|---|---|---|---|
| 0.5 s | 43.1 / 1.4 / 47.8 | 6.4 / 7.3 / 6.2 | 4.2 / 3.9 / 4.0 |
| none | 45.2 / 42.2 / 45.2 | 6.4 / 6.4 / 6.5 | 3.7 / 3.7 / 4.0 |
| 0.115 s (input comes while it measures) | 46.5 / 49.9 / 43.8 | 7.0 / 6.4 / 6.8 | 3.8 / 4.2 / 4.1 |

All answers the same. tests/bench.py shows it only in its first run with a seed, when it
computes the true answers between load and index.
Decision: new default: the work moves to where nobody waits. Weakness: a bulk load of
vectors that never get an index costs 30-75 ms of both cores once, while nothing comes.
(The proposal also names INSERTs of 1,000 vectors of which one in thirty takes 90-105 ms
instead of 5: that is no measuring, the rows that waited until they were an eighth of the
table are placed, 3 us each; in a moment without input that happens before.)

## storage: what one change starts, in a process of its own (2026-12-25, main)
Statements with foreign keys' actions, triggers and upserts read their tables whole in
a process that had not read them: 12-120 ms where sqlite3 takes 1-4. They ran in a
savepoint of their own, and stand-ins for writes (cold_write.c) knew one table and one
statement. Now such a statement has one stand-in after the other, kept as in a
transaction (cold_txn.c; one that a savepoint's snapshot has is copied): the parent's
rows, then the children found by their index, table by table (fkey_act.c); on a table with
triggers each row and each statement of the triggers (trigger_rows.c, split off
trigger.c); an upsert's rows with those they may meet; commands of keyword tables. An
UPDATE of a unique column looks its new values up when it has them.
A process each, 100,000-300,000 rows, ms, before -> after (sqlite3 3.55):
- foreign keys: DELETE of a user with projects, tasks (reached two ways) and notes 52 -> 2.6
  (3.1), of a project 56 -> 1.0 (2.7), one that nothing refers to 45 -> 1.3 (1.6), a code
  with ON UPDATE CASCADE 11 -> 2.8 (2.0), INSERT OR REPLACE of a user 51 -> 0.7 (1.2)
- triggers: a row of a table with a keyword index kept by triggers, INSERT 124 -> 0.9 (1.6),
  UPDATE 121 -> 0.7 (1.7), DELETE 18 -> 1.3 (1.8); an account's balance and an audit line
  46 -> 0.5 (1.4); a trigger that changes its own table 13 -> 0.6 (1.3)
- upserts 27-33 -> 0.4-1.6 (0.3-1.8); UPDATE of a unique column 37 -> 1.7 (1.1), of the
  INTEGER PRIMARY KEY 21 -> 1.9 (1.5)
In memory nothing changed (triggers and cascades of 30,000-50,000 rows, medians of 11 in
turn). Probe: probe_cold_write.py with trees, all actions, 14 more triggers, a keyword index
kept by triggers: 330,000 statements, and probe_triggers.py, probe_fkeys.py, probe_upsert.py
with a process per statement against sqlite3.
Found on the way: a multi-row upsert that names `rowid` in a table without INTEGER
PRIMARY KEY ignored the rowids given (upsert_bulk.c); the keys of deferred foreign keys
noted by a statement that failed were looked at by COMMIT; `INSERT INTO ft(ft, …) SELECT
'delete', …` was an unknown column.
WITHOUT ROWID tables, too (25 Dec 06:15 UTC): a new row's place by a binary search in the
tree, which is in the key's order, its label between those of its neighbours: 17-30 ->
0.2-0.6 ms at 200,000 rows (1). Found by the wider probe, wrong since triggers on such
tables exist (22 Dec): an UPDATE of the PRIMARY KEY of more than about 20 rows that lie
together, with a trigger, changed only the first of them (all rows get new labels when no
number is left between two, and the statement had noted the old ones; rows are followed
by their key now, as SQLite does).
Still whole: ADD COLUMN with a DEFAULT (150 ms; 1.4).

## Rows put together (2026-12-25): the table's rows as they were
| Area | Method | Status | Key numbers | Branch or commit |
|---|---|---|---|---|
| vector_index | groups of lists (ivf_groups.c, ivf_est_groups.c, 2026-12-23; the estimate's sample relative to its lists' means, 2026-12-24, MINIDB_IVF_SAMPLE): lists whose centroids lie together share a bound; exact searches walk groups and lists in one order, those below recall 1 open a group only when the estimate cannot do without its lists; same answers; from 256 lists on when they are clusters; `MINIDB_IVF_GROUPS=0`: without | default (all ivf methods) | one process, 1M, CPU per search: r95 128 -> 100 us, r99 150 -> 125, exact 233 -> 190, with cat < 10 120 -> 84, 109 -> 84, 139 -> 71, exact cat = 7 105 -> 44; the relative sample x1.03-1.09 more | exp/vector_index-tree at 298ae46, exp/vector_index-relsample at f162e25 |
| vector_index | placement by groups checked (ivf.c assign_run, 2026-12-23): without AMX tiles a row farther than 3x the usual squared distance from the centroid its near groups gave is tried against all; `MINIDB_IVF_PLACE=fast`: not | default (without tiles) | no tiles, 1M: exact search 68 -> 6 lists; hybrid 0.096 -> 0.014 s (0.207 -> 0.037 on the explorer's machine) | exp/vector_index-place at 6280b3f |
| vector_index | first codes scanned by tables (ivf_bits.c bits_scan_cols, 2026-12-24): the signs by columns, 8 dimensions of 64 rows a line, partial sums of the query looked up with vpshufb; `MINIDB_IVF_SCAN=tables`/`planes` ; the query's planes made with AVX2 (planes_avx2): 3.1 -> 1.25 us a search | default without VPOPCNTDQ, else kept; the planes: default | 1M, one process, CPU per search: imitated Cascade Lake r95 234 -> 152 us, r99 289 -> 187; AVX2 only 277 -> 183, 338 -> 241; with VPOPCNTDQ x0.97-1.01 | exp/vector_index-tables at fa06951, exp/vector_index-qplanes at b481915 |
| access path | column index stored in the file (colidx_file.c, 2026-12-21): 8-byte prefix of the first column + rowid per row, sorted; written once, later changes found by page births; `=`, IN, ranges, ORDER BY … LIMIT and joins on cold tables | default for tables not in memory | 1M rows / 1.4 GB, fresh process: rows by an indexed value 0.8 s -> 5-45 ms (10k rows found), ORDER BY indexed LIMIT 6 ms; 16 MB per 1M rows | main |
| access path | value indexes in the file (cold_index.c, 2026-12-23 14:45 UTC): indexes on expressions, NOCASE / RTRIM and partial ones stored as the column indexes are (two 8-byte prefixes + rowid); cold lookups, joins and uniqueness checks use the first two items of every index | default for tables not in memory | one statement per process, 300k rows, 135 MB: by a partial index 22.5 -> 2.0 ms, a NOCASE name 4.0 -> 1.8; 80 everyday queries 1745 -> 1575 ms in all (sqlite3 949; what is left reads whole tables) | main |
| access path | ends of a stored index by its rows (cold_edge.c, 2026-12-23 15:10 UTC): entries that share a bound's 8-byte prefix are searched by reading ~2 log2(n) of their rows (one changed since is passed over), so runs are exact; ORDER BY … LIMIT (also along NOCASE and partial indexes, or by rowid behind equalities), min() and max() (from 2026-12-30 on of an indexed expression, too, and its first groups: 200,000 rows, one statement per process, 16-57 -> 2 ms) then read only the rows they need | default for tables not in memory | one statement per process, 300k rows: a text among many that start alike (https://…) 21.9 -> 2.0 ms, a day's 1440 of a year's times 32.5 -> 2.7, the last three 42.9 -> 1.8 (all read the table before) | main |
| join | loop order by the tables' real sizes where the result cannot show the order of the rows (joinown.c, 2026-12-23): own conditions tried on 128 rows, rows per key from the index or equal pairs of a sample, exact counts for what an index finds; taken if thought to cost less than 0.6 of SQLite's order; not for queries that start from 2,000 rows or fewer | default | 300,000 orders, 30,000 customers: count for customers LIKE '%99%' 38 -> 2.3 ms (sqlite3 17), sum for vip customers 18-38 -> 9-11, every 1000th order by city 82 -> 13 | main |
| join | the first rows of the table a join is ordered by lead (lead.c); the order of loops by real sizes also for plain rows, which are sorted as SQLite's loops give them (2026-12-25) | default | posts with their number of comments ORDER BY created DESC LIMIT 20: 115 -> 0.9 ms (sqlite3 82); comments of posts WHERE views > 9990: 11.5 -> 0.11 (14) | main |

## list_codes: centred (proposal exp/list_codes-centred at 8213a43, reviewed 2027-01-02 12:45-12:52 CET, new default)

Idea (explorer): an exact search over a list walk reads the int8 copy of every row of the
query's data cluster: 3,320 bounds and 156 exact distances a search at 1M rows. Nothing
splits the cluster (see "exact search: …", 2026-12-22), so the bound has to get narrower. It
is `a ± |q||e|`, e = what the codes miss, as if e pointed at the query. With u the direction
of the list's centroid, e = t·u + e' and q = α·u + q', so `q·e = α·t + q'·e'` and `|q'·e'| ≤
sqrt(|q|² − α²) · sqrt(|e|² − t²)`: as certain, and narrower the more of the query lies along
the centroid (cosine 0.79 on the bench's data), while e, being rounding, hardly does. t comes
from what the list has, `x·c = (1 + |c|² − r²) / 2` with r the member's distance to the
centroid, and the codes' product with c: no vector is read again, loads cost what they did.
With a filter the rows that their bounds leave wait for the end of their list and get their
exact distances nearest estimate first; without one that loses (the pass over the copies is
what the walk waits for). Not built: planes of 4 bits (the first leaves 27% of the rows; a
row's time is its bytes from memory plus 5 ns), six bits packed (would give back what this saves).

My numbers (2 cores ARM64 at 3.4 GHz, 384 dimensions, both bounds in one process, CPU time a
search, medians of 3 processes of 400 queries; the explorer's on a Xeon with VNNI in brackets):

| Exact search | int8 | centred | |
|---|---|---|---|
| 1M rows | 181 us | 144 us | x1.25 (x1.11-1.20) |
| 1M, cat < 50 / cat < 10 / cat = 7 | 139 / 70 / 34 | 110 / 55 / 34 | x1.27 / x1.27 / x1.02 (x1.07-1.16 / 1.09-1.22 / 1.00) |
| 200,000, all / cat < 50 / cat < 10 | 62 / 48 / 25 | 47 / 33 / 21 | x1.33 / x1.45 / x1.20 (x1.17-1.23 / 1.20 / 1.09-1.19) |

tests/bench.py in turn, medians of 4: vec_exact x1.10, vec1m_scan x1.24, vec1m_exact x1.23,
_f10 x1.09, the others (index builds, recall below 1) x1.00-1.06. 0 of 2,800 pairs of
searches differ; probe_list_codes.py with three new seeds 0 differ. Searches below recall 1
and filters that are scanned first do not read these copies. l2 lists stay as int8 has them.
Allowances for rounding are spelled out at `ivf_centre_slack`: whoever makes the members'
distances r less exact than `ivf_reach` assumes has to look there.
Open (explorer): prefetching a waiting row's vector and computing it some rows of the next
list later would keep the pass busy and need 38 exact distances instead of 77: about 8%.

## worker_wake: apart and early (proposal exp/worker_wake-apart at ae543bb, reviewed 2027-01-02 12:55-13:12 CET, kept)

Idea (explorer): every search benchmark is one block of statements after a pause, for vec_exact,
vec1m_scan and keyword the first of its process. On a virtual machine (Xeon, KVM) the second
statement thread then began 0.85-1.5 ms late, on the core the main thread was on, in 14 of 14
processes: the kernel wakes a thread on the core it ran on last, or the waker's, unless it
sees an idle one, and a virtual core that has halted does not count as idle. **apart** sends
every sleeping thread to a core of its own before it is woken (two system calls a thread, in a
block that follows a wait); **early** also begins the first run of a process at once. Not
tried: binding the threads for good (the kernel could not move them away from a busy core).

| First block of a process (tools/worker_wake_ab.py), ms | kernel | apart | early |
|---|---|---|---|
| explorer, Xeon 2.1 GHz under KVM, 200k rows, 10 exact searches | 1.96 / 2.15 / 2.22 | 1.83 / - / 2.07 | 1.67 / 1.76 / 1.80 |
| … 1M rows, 50 searches | 9.66 | 8.24 | 8.17 |
| mine, ARM64 at 3.4 GHz (Firecracker), 200k rows, 12 processes each | 1.15 | 1.20 | 1.14 |

Mine with the truth computed anew (`tools/method_ab.py … --fresh-truth`, medians of 8):
vec_exact 1.1 / 1.1 ms, vec_index_query 5.3 / 5.2, keyword 11.1 / 11.1 (kernel / early); pk_lookup,
index_lookup, load_rows, group_by, range x0.98-1.03. The main thread ran 5 of the first run's 9
statements with every method: here the kernel does it right by itself.
Decision: correct (probe with all cores and bound to one, 2 and 4 threads: 0 problems), no loss,
and no gain that I could measure on this machine: kept, kernel stays the default. Whoever
runs next on an x86-64 virtual machine measures it again (`tools/worker_wake_ab.py`, and
`tools/method_ab.py worker_wake kernel early -n 16 --only vec_exact --fresh-truth`) and makes
early the default if it holds up (x1.05 or more): move its row to the front in methods.c.

## input_wait: light (exp/input_wait-light, the explorer's, dropped 2027-01-02, not reviewed)

The main thread waits for input in steps of 50 us instead of asleep in read(), so that its
virtual core is not taken off the processor (the host polls a halted core for 200 us). One
statement after a pause of 1 s 0.28-0.35 -> 0.12-0.15 ms, 10 exact searches 1.09-1.20 -> 0.86;
steps of 200 us and more gain nothing. But blocks that come right after another process worked
(the harness computing the truth) lose: vec_index_query x0.94, vec_filter50 x0.88, vec_filter1
x0.90, and the wait costs 8% of a core. What a pause costs otherwise: worker_wake above.

## ARM64 measured (2027-01-02, main; the first run on such a machine)

2 cores at 3.37 GHz (Firecracker), ARMv8.6-like without SVE: SDOT, I8MM, BF16, 2 SIMD
instructions a cycle (16 bytes each), 2.4 loads; 2 MB second-level cache a core; reads 71 GB/s
from it, 38 from the third level, 21 from memory. Times repeat within 1-2%: a good machine to
measure on. Before that day the NEON code had only run on the C model. All tests passed at once.

- Where time went: embedding 77% in the SDOT products (at 97% of what the processor can) and
  16% in attention. USMMLA does twice the products: written with six rows gcc moved the
  weights' loads ahead and spilled (13.7 s), an empty asm after every output keeps the order
  (11.5); laying two rows' inputs side by side once per product instead of once per block of
  outputs saves 11% of the instructions; asking for the next outputs' weights takes a short text
  from 1.24 to 1.06 ms on one thread (they come from the third level). Attention in bf16: the
  scores and the product with the values by one 8 x 8 kernel of 2 x 2 corners, the softmax on the
  numbers as they lie: 2.9 -> 1.2 ms of a text's 11.5. FF_ROWS of 32 or 48 instead of 64: nothing.
  gcc: one body per 8 inputs (not the two of 16, which it unrolls and then moves sums about) 3.7% less,
  the softmax two queries at a time, all in registers, 1%: 10.1 -> 9.6 s; clang's build is another 3% quicker.
- Searches: the 1-bit scan by planes took 31% of a search, the refinement 17%, the centroids in
  f32 14% (44% with a filter of 1%): now 14, 13 (and 9 waiting for the codes) and 7. A table scan
  of 64 rows x 384 dimensions is 7 instructions per 16 rows and 8 dimensions. Numbers of a vector's
  text went through parse_double with 128-bit divisions: 8 -> 5 us a vector (45 cycles a number;
  exp/vector_parse-blocks does it in 12 with AVX-512, a NEON version by commas should reach ~12-15).
- gcc 13.3 at -O1 on ARM64 compiles `(a > b) - (a < b) < 0` of unsigned numbers, inlined behind
  another comparison, as a signed comparison (combine pass): texts of an IN list were not found
  in the probes' -O1 builds. -O2 and the checking build were right; order_u64 (util.h) avoids it.
- sqlite3 works bm25() out with fused multiply-adds there: 14% of two-word ranks differ in the
  last digit from x86-64's and from minidb's. tools/sqlite_fused.py tells; the gate only notes it.

## vector_index: an exact search first, where a filter asks (2027-01-02, main)

With area list_codes' centred bounds the exact walk had become quicker than the approximate one for
every filter: us of processor time a search at 1M x 384 (ARM64), target 0.95 / exact: no filter 115 /
164, cat < 50 162 / 126, cat < 10 75 / 64, 4% 54 / 46, cat = 7 115 / 38, 0.5% 122 / 110. Both read
the same 3,330 rows (the query's data cluster), but the estimate scores all 2,000 lists (below 2% of
the rows it cannot go by groups), and its ranks by codes are no help where the filter leaves 34 rows.
On the Xeon the same order: vec1m_exact_f1 2.8-3.3 ms against r95_f1's 3.6-5.2 (29 Dec).

So a filtered search below recall 1 (terms on column copies that decide alone) runs the exact walk
with a limit, ten lists' worth of rows: after each of the first four lists the rows within the k-th
distance so far are counted in the order's heap (`left_within`: nothing beyond the bound is looked
at); if they fit it goes on to the end, recall 1, else the estimate begins. What decides whether that
is tried at all must not be the clock or the searches before (the same query would get other rows):
the index measures on 12 (6) of its rows how deep, 32, 256 or 2,048 rows, such a search stays within
the limit. A filter that keeps the share s goes as deep as k / s. No row is read for that: in many
dimensions the way from the query to a centroid and from there to a row are at nearly right angles,
so d² = D² + r² is close enough (with exact distances 24-34 ms at 1M, so 0.6 ms, the same depths).

Data less clustered (200,000 x 384, 300 centres, spread 0.3 … 3 around them, wall us a search, before
/ now): 0.3: 50% 52 / 39, 10% 34 / 31; 0.45: 50 / 36, 34 / 29; 0.6: 63 / 48, 44 / 44; 0.8 and more, and 3,000
centres: not tried, as before. A first version that tried always cost those 25-50 us a search; one
that asked after the first list alone gave up half of the searches at 0.6 (the first list need not
be the query's own).

Exact searches with a filter now stop where looking at all rows that it keeps would be quicker:
200,000 rows, 1% kept 344 -> 137 us, 0.5% 332 -> 125. Left: that scan alone takes 62 and 39 us on this
machine (15 ns a row; the constants in ivf_walk.c, 60 ns, are the Xeon's): for both, depth beyond
what the index measured could go there at once.
