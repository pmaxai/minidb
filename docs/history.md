# History

Older reflections from PROGRESS.md, newest first.

## Reflection 57
2026-12-30 12:28 UTC, reflection 57 (same run, 5 commits since the last, four of them large).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (10,379 scripts, 0 problems) and 25 min on a few-rows build with
  sanitizers (664,000 statements, 0); every method, small_limits.sh, arm64.sh; all probes under valgrind (only harmless
  reads, gone); cold_probes.sh with 7 new seeds, few_rows.sh --probes with 3.
- Gains (150,000 orders, 400,000 items; ms): parents with sums of their children 40-50 -> 9-14 in memory, joins with a
  LIMIT alone in a new process 17-82 -> 1, rows without a partner 25 -> 3.5, UNION and EXCEPT 21-62 -> 2-7, joins grouped
  right after a single change 23-48 -> 1-14. Of 250 everyday queries 7 are slower than SQLite's in a new process, 1 in memory.
- What keeps coming back: a way through a table in the file that is given up after its rows went by, and whoever comes
  next takes the empty stand-in for the table (three of the last eight wrong answers). Now the stand-in itself begins anew.
- What found the rest: new seeds (a probe that passed a hundred times fails at the next one), valgrind on a build with low
  limits (random memory that sanitizers do not see), dmesg (crashes that a probe took for "no answer").
- What wasted time: speed of queries that no one asks (LIMIT 20000 of groups); each of them was as fast as SQLite before.
- Speed: full benchmarks alternately with 28 Dec (medians of 3, the suspicious ones of 11): nothing slower but lookups by
  2-5%, which are back. Every new shortcut costs all statements ~30 instructions: guard it by what the statement has.
- Next: 1. EXPERIMENTS ideas for the explorer below; 2. (done 16:00 UTC: parents with sums of their children); 3. ORDER BY max(child.x) LIMIT by groups (28, 15); 4. order of
  fills by estimates (cold_join.c); 5. a kept copy whose other table changed: values anew in place, rows not touched.

## Reflection 56
2026-12-29 20:40 UTC, reflection 56 (same run, 12 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (11,236 scripts, 0 problems); every method, small_limits.sh, arm64.sh.
- Gains, mostly the first query of a process on 200,000 chunks: groups, windows and mixed scores by a search (70-410 ->
  8-35 ms), exact searches by the short codes in the file (65-220 -> 5-9), keyword searches with ranks and joins (30-330 ->
  10-60), subqueries bound once (400 -> 86); in memory the first rows per group and mixed scores (11-103 -> 3-10).
- What keeps coming back: five wrong answers since 05:05, all of tables still in the file (rows of an approximate search
  taken for all, a second round on half a stand-in, NULLS LAST). Each new way through a stand-in has to know that rows may
  not be there. What found them: probes that ask the same in a new process for every query (cold_shell.py), a build with
  low limits, and two that make queries as an application does (probe_search_mix.py, probe_file_exact.py). None is left
  that a probe knows of.
- Design: which source of a join is filled first was a fixed order with one limit (1,000 keys); now a frequent word waits
  for the others. A real estimate per source (rows named, cost of a lookup, of a pass) would replace four such limits.
- What wasted time: a cap below which later searches look (no gain: the pass costs the same); raising limits one by one
  where the first estimate was wrong: measure what a phase costs (breakpoints with a clock) before changing a limit.
- Speed: full benchmarks alternately with 28 Dec (three times each, the million vectors ten times more): nothing slower. The
  machine is a tenth to a half slower tonight than at 02:00 UTC, for both versions.
- Next: 1. EXPERIMENTS ideas for the explorer below; 2. an automatic index for `column = constant` once scans have cost as
  much; 3. GROUP BY over UNION ALL by parts; 4. order of fills by estimates (cold_join.c); 5. everyday statements of an
  application with many small transactions, from a new process each.

## Reflection 55
2026-12-29 02:20 UTC, reflection 55 (same run, 10 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (9,553 scripts, 0 problems); every method, small_limits.sh,
  arm64.sh; every probe on small thresholds (148 of them; two reports, see below).
- Gains, 96,000 chunks or 500,000 orders: best chunk per document with thresholds and other aggregates (3-9 -> 0.2 ms),
  related documents (195 -> 1.3), semi- and anti-joins (12-60 -> 0.2-2), items of one row beside a large table (28-75 ->
  1-12), WITH tables read several times, searches from the file by a stored row, a distance or several vectors (12-150 ->
  1-4 ms).
- What wasted time: rounds of nearest rows, more each time, for "all within a distance" made wide thresholds slower; one
  search with the distance as its bound from the start, given up when the centroids say there are many, was better at
  once: ask the index the real question instead of a loop around another one. Two gates failed on the probes' own ties
  (4 or 4.0 for both, order of equal ORDER BY keys): such are now left out where the probe makes the data.
- Design: many of the ten were the same step: a query as people write it is turned into one that a fast path knows
  (onerow, subbest, cteown, wherefix). Each such step needs its own probe against the unchanged form, and the affinity
  and collation of what it replaces (four of the bugs found before the gate were these).
- Speed: full benchmarks alternately with 28 Dec (three times each, both orders): nothing slower.
- Next: 1. `tools/probe_slow.py` with new seeds, search forms first; 2. a wrapped run of every probe on small thresholds;
  3. GROUP BY over UNION ALL by parts; 4. an automatic index for `column = constant` once scans have cost as much;
  5. searches from the file where vectors are missing.

## Reflection 54
2026-12-28 06:30 UTC, reflection 54 (same run, 10 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (11,796 scripts, 0 problems); every method, small_limits.sh,
  arm64.sh clean; every probe with five new seeds, twice on a build with small thresholds.
- Gains: hybrid scores and searches over joins as queries on one table (9.4 -> 1.7 ms, 16 -> 2.3), best chunk per
  document with vectors missing (2.7 -> 0.2), searches with joins in a fresh process (50-95 -> 1-5 ms), bounds by angles.
- What wasted time and hurt: five wrong answers reached main in this stretch, alive for 1 to 20 hours, each in a path
  that a speed step had touched and each found by a new seed or a new probe, not by the gate (its seeds change, but
  its rounds are few). Now before the gate: `tools/few_rows.sh --probes` (every probe on small thresholds, 6 min), and
  for each new path a probe of its own with NULLs, gaps and ties (probe_errors, probe_keyword_star, probe_cold_search).
- Design: rows come in SQLite's order by a model of its planner; whatever changes WHERE or the direction of a walk
  has to say so to that model (Select.where_was, Scan.reverse). Two of the five were such.
- Speed: full benchmarks alternately with 27 Dec, both orders: nothing slower; load_rows, inserts, vector queries equal
  or a little faster.
- Next: 1. partitions and frames of windows over star joins; 2. grouped scores of hits in a fresh process (77 ms: the
  chunks' columns come from an index, their vectors are not needed); 3. window functions by columns; 4. EXCEPT and
  INTERSECT … LIMIT ended early; 5. WITH tables as partners.

## Reflection 53
2026-12-27 12:15 UTC, reflection 53 (same run, 10 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 9 min (8,553 scripts, 0 problems); every method, few_rows.sh,
  small_limits.sh, arm64.sh clean; every probe with seven new seeds: what they still reported were versions of
  SQLite that part, or orders left open (those probes know it now). Race detection found two races, one a day old, one of
  27 Dec (a list of column copies searched without its lock): fixed, and tools/races.sh is part of the gate now.
- Gains: reports by star joins, subqueries as lookups, tables without keys (55-133 -> 2-11 ms); nearest rows and
  near pairs, also of the same topic (1-3 s -> 0.05-0.3); ADD COLUMN … DEFAULT without writing rows.
- What keeps coming back: new paths miss a kind of value that an older one had (BLOB keys in star joins: wrong for 7
  hours). A probe that only repeats the shapes of the feature does not find it: setups with odd values in every column do.
- Found late: a source that would not compile on macOS (since the night). The gate runs macos.sh and warnings.sh on changed
  files now, and stopped a warning of gcc 12's kind at once.
- Speed: full benchmarks alternately with 26 Dec: nothing slower; vector searches 5-30% faster, group_by 73 -> 46 ms.
- Next: 1. window functions by columns; 2. partitions of a window by a star join's column; 3. EXCEPT/INTERSECT … LIMIT
  ended early; 4. rows that REPLACE deletes while an UPDATE still reads them (one of 660,000 probe statements); 5. WITH
  tables as partners.

## Reflection 52
2026-12-27 02:00 UTC, reflection 52 (same run, 9 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (6,260 scripts, 0 problems); few_rows.sh, small_limits.sh, race
  detection clean; every probe with three new seeds: one real wrong answer, an old one that new row estimates uncovered
  (sides of an OR that read a later table; fixed).
- Gains: correlated subqueries keep their memory (1 GB -> 20 MB), fixed conditions folded, key filters and star joins
  (500,000 rows by the columns of three other tables: 60-150 -> 2-26 ms, beside sqlite3's 400-900).
- What keeps coming back: two commits brought a wrong answer each that the next gate's seeds found. So: tools/all_probes.sh
  with a new seed (7 min) before every push that changes a path that many queries share.
- Wasted: two gates stopped by known ties; one claim that a gate had passed before it had.
- Speed: nothing slower than on 26 Dec (alternating quick runs; differences of single runs were noise).
- Next: 1. window functions by columns; 2. scalar subqueries as lookups in star joins; 3. INTERSECT/EXCEPT … LIMIT ended
  early; 4. DELETE of all rows, INSERT OR REPLACE; 5. groups by long texts from the copies.

## Reflection 51
2026-12-26 13:38 UTC, reflection 51 (same run, 17 commits since the last).
- Deep checks: full checking run 6388/6388; fuzzer 10 min (8,073 scripts, 0 problems); tools/few_rows.sh found the row order
  of `k IN (…)` over an index of our own (fixed), nothing else; probe_server_reads with race detection clean.
- Gains: one search asked in all the ways people write it (51 forms, then 60 filters, permission tables): cases 20-5000 times
  slower than the plain form, each a general gap (constants put in too late, no copy of a JSON field's values). Two wrong
  results found on the way were old: `EXISTS (… = t.rowid)` and `ORDER BY v NULLS LAST` in joins.
- What keeps coming back: a fast way that knows only plain columns. A stand-in that rewrites statements (rowid_shell.py,
  30 lines) tests every such way at once with the probes that are there: cheaper than new probes.
- Wasted: two gates stopped by random seeds that showed old, rare differences.
- Speed: nothing slower than on 25 Dec (nine alternating quick runs).
- Next: 1. the same sets of forms for keyword and hybrid searches (done 16:22 UTC); 2. INTERSECT/EXCEPT … LIMIT ended early;
  3. DELETE of all rows, INSERT OR REPLACE; 4. groups by long texts from the copies.

## Reflection 50
2026-12-25 18:20 UTC, reflection 50 (same run, 13 commits since the last).
- Deep checks: full checking run 6388/6388, fuzzer 10 min (7,890 scripts, 0 problems),
  small_limits.sh (one limit of 10 ms missed on a loaded machine), every probe that is not
  in the gate once in two builds: ok, but for what probes themselves had wrong.
- Gains: queries put around the queries of the public tests (tools/around.py) found more
  in four hours than 500,000 random ones: USING without the column's collation, equal rows
  under windows over groups, JSON through subqueries, a LIMIT that SQLite takes out of a
  subquery, joins by IS (30 -> 0.03 s). Random tables had been the same few shapes.
- What keeps coming back: SQLite's merging of subqueries decides answers, not only speed
  (which rows a LIMIT keeps, the order of equal rows, JSON or text). src/fold.c now follows
  its rules for LIMIT, ORDER BY, USING; not for DISTINCT, groups and table functions.
- Wasted: ~40 min in gates stopped by probes whose own allowances were too narrow
  (probe_push, probe_join_shapes): a new probe first runs with 10 random seeds.
- Speed: nothing slower than on 24 Dec (alternating runs; tools/bench_reps.py for the
  searches of 3-5 ms); group_by 0.08 -> 0.044 s, embed_docs_minilm 2.9 -> 2.7.
- Next: 1. the same idea for changes: statements of the public tests on tables with extra
  indexes and triggers that do nothing; 2. top-k of groups when ORDER BY = GROUP BY; 3. the
  server under changes of the schema; 4. ADD COLUMN … DEFAULT without writing rows.

## Reflection 49
2026-12-25 07:45 UTC, reflection 49 (same run, 10 commits since the last).
- Deep checks: full checking run 6388/6388, fuzzer 10 min (8,252 scripts, 0
  problems), small_limits.sh, arm64, macOS, all methods: ok, but for one limit of
  10 ms in a loaded machine. warnings.sh had three (a gcc 12 might have stopped at
  them): fixed. It was not run after the last commits, and nothing said so.
- Gains: changes in a process of their own (foreign keys, triggers, upserts, keys)
  12-124 -> 0.2-2.8 ms, found by timing every kind of change once in a file.
- Bugs were found where a probe did not look yet, again: rowids in upserts, WITHOUT
  ROWID with triggers, `IN ((SELECT …))`, dates with zones in modifiers. 700
  statements written by hand found as many kinds as 500,000 random ones: both are
  needed (unittests/sql/all_*.sql, tools/compare.py).
- Wasted: ~30 min making dates as SQLite 3.55 has them, though DEVELOPMENT.md ("Which
  SQLite") says to ask 3.45, too; probe_dates.py now asks both and compares what they
  agree on. Two gates at the same time garble their log.
- Sources over 1,000 lines are split (parser, expressions, JSON paths, dates).
- Next: 1. the other probes with random functions ask both SQLite versions; 2. what is
  still slower than sqlite3 in a process of its own (EXISTS over many rows, a new
  column with a DEFAULT, AVG over groups of a file); 3. full benchmark; 4. the server
  under changes of the schema.

## Reflection 19
2026-12-19 20:55 UTC, reflection 19 (15 commits after reflection 18;
exploration session).
- Deep checks: full checking run 2579/2579, sql_regress 66/66, probes
  (vector_scan incl. dims 130–1000 and the check build) equal; fuzzer
  600 s: 14942 runs, 0 problems.
- Gains: exact vector search 3-4x in two steps: a bulk INSERT codes the
  int8 copy (no 50 ms first-query coding) and a 4-bit copy filters first
  (the scan is memory-bound: fewer bytes, not faster kernels: the VNNI
  kernel alone gave 5-10%); ivf skips list members by int8 bounds
  (vec_index_query ~0.085 -> 0.05 s); embed buffers 64-byte aligned
  (-12%); parser exits early on , and ) (load_rows -15%).
  Waste: embed batching (neutral on 2 cores, kept), aligned int8 codes
  (no gain, not kept), the fuzzer run I broke by rebuilding minidb-check
  under it (rule: no builds while tools/fuzz.sh runs).
- Recurring/design: scans of copies hit memory bandwidth (14 GB/s per
  core, 18-28 GB/s on 2, varying by hour); next gains come from reading
  less. The int8/4-bit copies are rebuilt after reopening a file (not
  persisted). bert.c and vcache.c crossed 800 lines: split (bert_ops.c,
  vcache_kern.c).
- Trend (perf/results.csv, same machine): nothing slower over the day;
  single_inserts flat at ~1.6-1.7 s (166 us per commit) is the one
  benchmark not touched for a while.
- Next 10 iterations (exploration until 00:35, then build):
  1. A fresh full benchmark for README/PROGRESS; docs.
  2. single_inserts: 166 us per one-row transaction, of which two
     fdatasync ~50 us each (data, then meta): one sync with per-commit
     page checksums in the meta is possible but risky (Ideas).
  3. (Checked: file mode is not slower for indexed queries; an earlier
     gap was the machine's noise.)
  4. Build session: hidden-test risks first (stages 8-10 have no public
     tests): re-read SPEC 8-10 and probe them against sqlite3.

## Reflection 18
2026-12-19 19:20 UTC, reflection 18 (16 commits after reflection 17;
exploration session).
- Deep checks: full checking run 2579/2579, sql_regress 66/66, probes
  (vec_index, filter_scan, fts_topk, group/agg/window, index/range/desc)
  equal; fuzzer 600 s: 14551 runs, 0 problems.
- Gains: filter_scan columns (filter1 5x, hybrid -30%); ivf far-query
  check (hybrid vector part 16.6 -> 8.9 ms) and AMX placement (build 0.64
  -> 0.31 s, better lists); a second CREATE INDEX no longer invalidates
  the first (index_lookup/range benches scanned and rebuilt); list-scan
  prefetch (range 3-6x); keyword bags scored from posting counts (2x);
  AMX kernel chunks + fused GELU (~10%); int GROUP BY keys (-25%).
  Waste: int8 tiles (accuracy 0.989 < 0.99), direct tile stores, weight
  prefetch, a prefix bitmap (no measurable gain): all recorded, dropped.
- Recurring/design: caches must hold Row.refs (done for all); several
  per-table caches (vcache, colcache, colidx, fts) each sync by Row
  pointer: one shared row snapshot would cut refcount work (Ideas).
  Measuring: the machine got ~30% slower during the session; only
  same-run alternations are trustworthy (used throughout).
- Next 10 iterations (exploration until 00:35, then build):
  1. A fresh full benchmark for README/PROGRESS; docs.
  2. Remaining search costs: hybrid ~13 ms/q (vector scan floor ~7 ms),
     phrase/prefix keyword queries (1-1.3 ms), embed tile kernel (20-40%
     of AMX peak).
  3. Build session: hidden-test risks first (stages 8-10 have no public
     tests): re-read SPEC 8-10 and probe them against sqlite3 where possible.

## Reflection 17
2026-12-19 18:00 UTC, reflection 17 (14 commits after reflection 16;
exploration session).
- Deep checks: full checking run 2579/2579, sql_regress 65/65, every
  method's quick tests in both builds; fuzzer 600 s: 15236 runs, 0
  problems.
- Gains: three new default methods, all measured against the old ones in
  the same run: ivf (vec_index_query 2.89 -> 0.126 s), sq8 (vec_exact
  0.26 -> 0.15 s, hybrid -27%), bert_amx (embed_docs 55.9 -> 7.0 s,
  stage7 cosine >= 0.99997). Waste: little; the sq8 DESC bug and a stale
  cache were found by the new differential probe before merging.
- Recurring/design: caches keyed by Row pointers (vcache, ivf entries)
  must hold Row.refs, or a freed address comes back as another row (now
  done for both, as the FTS forward index did). Any new row cache must
  do the same (ARCHITECTURE "Vectors").
- Speed over time: perf/results.csv from this machine shows only gains;
  the remaining big costs: hybrid ~30 ms/query (scan of 200k hdocs rows
  for the semi-join, vector scan for far queries), filter1 6 ms/query
  (WHERE pass over row headers), embed of long texts (tile products).
- Plan for the next iterations (exploration until 00:35 UTC):
  1. Hybrid/filters: a contiguous numeric column cache (columnar shadow,
     like vcache) for WHERE passes and the semi-join key scan.
  2. bert_amx: one QKV product, GELU fused into the tile write-back.
  3. int8 tiles (TDPBSSD) as another embed method, if accuracy allows.
  4. Docs/README with a fresh full benchmark at the end of the run.

## Reflection 16
2026-12-19 16:30 UTC, reflection 16 (14 commits after reflection 15).
- Deep checks: full checking run 2579/2579, sql_regress all ok (all new
  files checked against sqlite3 when written); fuzzer 600 s: 7391 runs,
  0 problems. A crash on FROM-less queries in my covering-scan code was
  caught by the tests before commit.
- Gains: plan-dependent row order now close to SQLite's: join loop order
  for up to 4 inner tables (cost over permutations), covering index
  scans (also a join's outer table), IN-list lookups on the outer table;
  compounds keep SQLite's equal rows and column affinity; `x AND 0`
  folds at parse; `col MATCH … AND t MATCH …` scores the AND. Waste: an
  automatic-covering-index emulation that made the order probe worse
  (dropped, EXPERIMENTS Ideas).
- Recurring: none. Design: the planner imitation is now a real cost
  model (access.c perm_cost); keep it the single place for join order.
- Speed: the build session ends with the flat vector scan still the main
  search cost (26 ms/query at 200k); the exploration starts now.
- Plan for the next 10 iterations:
  1. Exploration vector_index (16:51-00:51): exact IVF with
     triangle-inequality pruning, then an approximate variant; WHERE per
     candidate; measured against flat (EXPLAIN shows the method).
  2. Persist or lazily rebuild the index; INSERT/UPDATE/DELETE upkeep.
  3. Then embed: cache of recent texts; bf16/int8 weights (exploration).

## Reflection 15
2026-12-19 15:57 UTC, reflection 15 (12 commits after reflection 14).
- Deep checks: full checking run 2579/2579, sql_regress all ok; fuzzer
  600 s: 7856 runs, 0 problems. probe_branch_file under ./minidb-check
  found qsort(NULL, 0) in my creation-order decoder (fixed same hour).
- Gains: row order now follows SQLite's planner where it shows without
  ORDER BY: DESC walks indexes backwards (probe_desc 129 -> 0 diffs),
  ORDER BY terms fixed by WHERE dropped, indexes used at any table size,
  GROUP BY tie order, two-table join loop order (probe_join_order ~90 ->
  ~18 of 240), covering index scans. Speed: first-statement point reads
  (open_query 0.12 -> 0.002 s full), IN sets (O(n·m) -> O(n)), vector
  WHERE numeric fast path (-13..-24%). Waste: an Expr-shrink "speed"
  measurement that was only bench order effects (alternate the order!).
- Recurring: none failing. Design: planner emulation lives in four spots
  (select.c presorted_scan/scan_covering/group order, access.c
  access_plan_order); USAGE "Indexes and query plans" lists them.
- Speed goals: search is still the flat scan (26 ms/query at 200k);
  the exploration (16:51) is exactly that.
- perf/results.csv: full run 15:40 UTC; no drift vs the earlier full run.
- Plan for the next 10 iterations:
  1. Exploration vector_index: exact IVF with triangle-inequality pruning
     (recall 1.0 by construction), then an approximate nprobe variant.
  2. Filtered vector search through the index (WHERE tested per list).
  3. Later explorations: embed cache + bf16 weights; lazy tables.
  4. Planner gaps: 3+ table join order, several covering indexes.

## Reflection 14
2026-12-19 15:15 UTC, reflection 14 (10 commits after reflection 13).
- Deep checks: full checking run 2579/2579, sql_regress all ok; fuzzer
  600 s: 7772 runs, 0 problems. New differential probes all equal to
  sqlite3: probe_scan_order, probe_group_order, probe_in_set.
- Gains: x IN (SELECT …) was O(rows × values) (56 s for 200k × 20k) ->
  hash set (0.58 s); scans in rowid order and GROUP BY in key order
  (LIMIT without ORDER BY, group_concat now pick SQLite's rows; probes
  showed 60–150 differences per 400 statements before); UPDATE SET rowid;
  stage 9 index lists in creation order; EXPLAIN QUERY PLAN; vector scan
  prefetch -20% (exact) / -16% (filtered). Waste: AVX-512 4x4 matmul
  (slower; the AVX2 kernel is already ~63% of peak).
- Recurring: none. Design: behaviour that depends on row order (scans,
  groups) was decided by data structure accidents; now explicit (sorted
  at statement end, groups sorted). Other order-dependent spots to check:
  DISTINCT output order (first seen, as SQLite without an index), compound
  SELECT order (UNION sorts in SQLite), window partitions.
- Design vs speed: vector search is memory-bound (prefetch got the scan
  to ~13 GB/s of ~18); only fewer bytes per query (IVF, quantized copies)
  can go further: the exploration at 16:51.
- perf/results.csv: no drift (same machine type, ±20%).
- Plan for the next 10 iterations:
  1. 16:51 UTC: exploration vector_index ivf (EXPERIMENTS "Plan"),
     measured against flat with EXPLAIN showing the method.
  2. Second method: sq8 quantized copy + exact re-rank (exact results).
  3. Check UNION/DISTINCT output order against sqlite3 (probe_compound
     compares sorted?).
  4. Later explorations: embed bf16/int8 weights (AMX); lazy tables with
     B-tree point reads (open_query).
  5. IN (SELECT …) index lookups when the subquery is small.

## Reflection 13
2026-12-19 14:20 UTC, reflection 13 (16 commits after reflection 12).
- Deep checks: full checking run 2579/2579; fuzzer 600 s: 7727 runs, 1
  problem: signed overflow of LIMIT 9223372036854775807 + OFFSET in my new
  top-k hooks (fixed, limit_huge.sql); 180 s more after the fix: see the
  run log. A deadlock found by tests while generalizing the embed pool (a
  helper started after its first job) was fixed before commit.
- Gains: open_embed 0.22 -> 0.013 s (tables read on first use),
  open_query 0.18 -> 0.12 s (read-ahead, one-load integer decode, no
  teardown in the fast build), load_rows 1.7 -> 1.2 s (parser literals,
  reader skips), single_inserts -20% (page cache), range -30% (CREATE
  INDEX sorts at once). Correctness: embed purpose prompts (SPEC item
  that was silently ignored), misuse_of_aggregate at prepare, CREATE
  TABLE checks CHECK/generated expressions, CHECK hints with values.
  Waste: two speed attempts that measured worse or flat (fast WHERE
  predicates in the vector scan: row blocks are the cost; short-input
  matmul kernel: slower).
- Recurring: none failing. Design: rows embed their vectors, so every
  per-row phase of a vector query touches 1.6 KB per row; contiguous
  per-column vector storage (or IVF lists with their own copies) is the
  structural fix, now planned for the exploration.
- Design vs speed goals: search speed is bound by memory traffic (scan)
  and by f32 weight math (embed); both need the exploration methods
  (ivf / f16-int8 copies; bf16-int8 weights).
- perf/results.csv: quick runs noisier this afternoon; no drift.
- Plan for the next 10 iterations:
  1. 16:51 UTC: exploration vector_index ivf (EXPERIMENTS "Plan"), then
     the sq8/1-bit full scan as second method; persist or lazily rebuild.
  2. Filtered search with ivf: filter-first for selective WHERE.
  3. Later explorations: embed bf16/int8 weights; per-table lazy loading
     with B-tree point reads (open_query).
  4. EXPLAIN QUERY PLAN rows showing access paths and vector methods
     (done 14:40).

## Reflection 12
2026-12-19 12:45 UTC, reflection 12 (10 commits after reflection 11).
- Deep checks: full checking run 2579/2579 (stage 7 included); fuzzer
  600 s + 420 s (5280 runs × 40 statements): 0 problem inputs.
- Gains: speed by top-k pushdowns: keyword 2.17 → 0.31 s (forward index +
  scoring loop), hybrid 4.19 → 1.4 s (semi-join filter + vector top-k),
  vec_index_query 6.5 → 2.6 s, vec_exact 0.60 → 0.27 s (one loop, all
  cores). Correctness vs real SQLite 3.52+: real → text (93–100% equal per
  value class, was 36–90%), compensated sum/avg. Waste: chasing SQLite's
  exact 15-digit round-trip check (no rule found), and the two-dot cosine
  (memory-bound: no gain).
- Recurring: none failing. Design: the executor had no planner; two
  pushdowns now sit in select_buffered (rank, vector). A small plan step
  (choose the access path once, incl. vector index methods) is where
  IVF goes, and EXPLAIN QUERY PLAN could print it.
- Design vs speed goals: vectors live inside Row blocks; the scan reads
  300 MB per query at ~18 GB/s (two threads): IVF or f16/int8 copies with
  exact re-rank are the only big wins left. Embed: f32 at ~94 GFLOP/s;
  this CPU has bf16 dot products and AMX tiles.
- perf/results.csv: quick runs this afternoon are noisier (vec_index_query
  0.09–0.20 s on the same binary); no drift beyond that.
- Most informative idea next: IVF as vector_index method (exploration).
- Plan for the next 10 iterations:
  1. Exploration from 16:51: vector_index ivf (k-means, nprobe by recall),
     plugged into scan_vec_topk; f16 scan with a rigorous bound as second.
  2. Keyword per-row bitmasks if keyword is still far from the best.
  3. embed: bf16 weights (avx512_bf16) as a method; then AMX.
  4. printf()/format() (SQLite core functions agents use).
  5. EXPLAIN QUERY PLAN rows (SCAN / SEARCH / vector method).

## Reflection 11
2026-12-19 10:58 UTC, reflection 11 (11 commits after reflection 10).
- Deep checks: full checking run 2432/2432; fuzzer 600 s: 16113 runs × 40
  statements, 0 problem inputs (150 s more after the fixes: 3727, 0).
- Gains: stage 10 finished (branches in files; eager page freeing: 2000
  commits on a branch 25.1 → 1.0 MB); two-MATCH bm25 as SQLite. The
  sqlite3 probe written in this reflection (probe_unrun.py) found that
  subqueries that never ran skipped their binding errors (~4% of random
  statements): fixed. Waste: the Expr-layout speed step (noise only).
- Recurring: none failing. Design gap behind the last find: binding is
  lazy (first run) instead of a prepare pass; the dry run patches it. A
  real prepare/plan pass would also be where IVF and top-k get chosen.
- Design vs speed goals: vector search is still a flat scan over row
  blocks (full bench: 200k × 384 f32 = 300 MB per query); hybrid's
  vector half is the same scan. Keyword top-k still scores every hit.
- perf/results.csv: no drift on either machine (2.30 GHz: vec_exact
  0.026–0.049 s, load_rows 0.143–0.155 s; 2.10 GHz similar).
- Most informative idea next: IVF + contiguous vector block (explore).
- Plan for the next 10 iterations:
  1. Keyword top-k (block-max over postings) for ORDER BY rank LIMIT k.
  2. Exploration from 16:51: vector_index ivf, contiguous f32 block,
     f16/int8 scan + exact re-rank; measure with 200-query scripts.
  3. Stage 9/10 probes: error positions and hints inside subqueries,
     CTEs and triggers of errors in branches (USE in a transaction …).
  4. --describe test script; minidb_schema in creation order.
  5. Hash join for unindexed inner levels; IN (SELECT …) lookups.


## Reflection 7

2026-12-19 00:00 UTC, reflection 7 (10 commits after reflection 6).
- Deep checks: full checking run 2432/2432 (also after every commit);
  fuzzer 600 s (incl. window queries): 19717 runs × 40 statements, 0
  crashes, sanitizer reports or timeouts.
- Biggest gains: new coverage for hidden tests (stage 8 window functions
  incl. over groups, stage 9 minidb_schema and --describe) and embed
  speed (texts of one INSERT on both cores 7.15 → 6.60 s, AVX2 GELU
  3.24 → 2.80 s per 100 texts, weights used from the mmap: open_embed
  0.09 → 0.033 s). Waste: two speed steps (softmax exp, cached query
  norm) whose gains were below this machine's noise; time CPU (user)
  and alternate ≥ 3 runs before building such small changes.
- Recurring: nothing failing; row order without ORDER BY differs from
  SQLite in places (tests sort those, SPEC "How tests compare").
- Design vs later stages: stage 10 (branches) is not started at all and
  stage 8 FTS5 is missing (keyword and hybrid benchmarks error = 0).
  The COW pager (meta pages, roots per table) suits branches: a branch =
  its own catalog root; pages shared until written. FTS5 needs a new
  table kind (virtual table) with its own inverted index stored as
  tables/trees, and a tokenizer interface (unicode61, trigram).
- perf/results.csv: this run's machine is 2.30 GHz (earlier 2.10 GHz);
  only same-run comparisons are meaningful.
- Most informative idea next: IVF as a vector_index method (exploration
  from 2026-12-19 16:51); full-size vec_index_query is ~90 ms/query flat.
- Plan for the next 10 iterations:
  1. Stage 10: CREATE/USE/DROP BRANCH, minidb_branches, --branch (COW).
  2. Stage 8: FTS5 tables (unicode61), MATCH (words, phrases, AND/OR/NOT,
     prefix, column filter), bm25/rank, highlight; then trigram.
  3. Hybrid plan: CTE LIMIT queries as indexed searches; hash join for
     joins against CTE temp tables.
  4. UPDATE/DELETE through rowid/column-index access paths.
  5. Exploration session: vector_index ivf (then hnsw), int8 BERT.

## Reflection 6
2026-12-18 23:00 UTC, reflection 6 (10 commits after reflection 5).
- Deep checks: full checking run 2432/2432 after every commit, 0 reports;
  fuzzer 600 s with a new prelude (indexed 300/400-row tables + access
  path queries, so index/join/range paths are reached): 8377 runs × 40
  statements, 0 crashes or sanitizer reports; 8 timeouts, all cross
  joins of 4–144 copies of the 300/400-row tables (mutation repeated
  "JOIN fa"; fuzzer no longer repeats inside those queries). One showed a
  real bug: `fa JOIN fa` made `fa.g` silently bind instead of
  ambiguous_column (fixed).
- Biggest gains: access paths. Rowid lookups (pk_lookup 9.4 → 0.014 s),
  column indexes (index_lookup 16.6 → 0.04 s), index nested-loop joins
  (join3 timeout → 0.02 s; group_by now measured), ranges + ORDER BY
  early stop (range 0.59 → 0.04 s), constant text vector arguments
  (19.6 → 0.12 s per 20 searches). Randomized probes against Python's
  sqlite3 (in the run's scratch space; worth a tools/ script) caught the
  composite-index tie order before commit. Waste: two embed matmul
  experiments (loop interchange, AVX-512) without first checking that
  one thread is already near the AVX2 FMA bound.
- Recurring: order of ties and of rows after INSERT OR REPLACE (table
  order ≠ rowid order) — only visible through group_concat.
- Design vs later stages: access paths live in scan.c (one table),
  access.c (join levels) and colindex.c (sorted positions, in memory,
  rebuilt after open). The stage 8 hybrid query joins docs to CTE temp
  tables without indexes: needs a hash join or temp index there, and the
  planner must see the inner LIMIT queries as indexed searches.
- perf/results.csv: embed_docs_minilm 7.8 → 9.6 s and load_rows 0.15 →
  0.20 s between runs 30 min apart, but same-run A/B shows equal builds:
  machine variance. Only compare within one run.
- Most informative idea next: int8 weights with AVX-512 VNNI for BERT
  (fewer, cheaper MACs) — the full embed_docs_minilm is over 60 s.
- Plan for the next 10 iterations:
  1. embed: the rows of one INSERT on both cores (per-thread scratch, no
     inner split), fast erf/exp → full embed_docs_minilm under 60 s.
  2. Stage 9: minidb_schema, --describe.
  3. Stage 8: window functions row_number/rank/dense_rank.
  4. Stage 8: FTS5 (unicode61, trigram), MATCH, bm25, highlight.
  5. Hybrid plan: hash join / temp index for CTE results; exploration
     session (from 2026-12-19 16:51): vector index IVF/HNSW, int8 BERT.

## Reflection 4
2026-12-18 22:05 CET, reflection 4 (10 commits after reflection 3).
- Deep checks: full checking run 2432/2432, 0 sanitizer reports; fuzzer
  540 s (40840 runs × 40 statements): 0 problems.
- Biggest gains: storage wired in (stage 6 117 → 288), change sets;
  tools/difftest.py keeps finding real SQLite differences.
- Recurring: SQLite behaviours that depend on visit order; probe each
  against Python sqlite3.
- Plan: stage 7 (models, tokenizer, embed, generated columns, BERT), then
  search speed (top-k, contiguous vectors, SIMD), lookups by key.
- Reflection 5 is due now (10+ commits since reflection 4).

## Reflection 1
2026-12-18 18:15, after 10 commits (first session, first run).
- Deep checks: full checking run clean (0 sanitizer reports); tools/fuzz.sh
  written and run for 5 minutes (see Done for the result).
- Biggest gains: the SELECT pipeline pieces in test-group order (tables →
  stage1 100%, ORDER BY/GROUP BY → stage2 100%); vector functions + plain
  ORDER BY gave most of stage 3 at once. Little wasted time; the typeless
  column affinity rule (BLOB, not "no affinity") cost one iteration.
- Recurring risk: empty StrBuf has buf == NULL → never pass it to
  memcmp/memcpy with n == 0 unchecked (UBSan caught one in hashmap).
- Design vs. later stages: in-memory rows (one malloc per row) are fine for
  stages 1–5 but not for speed. Vector search now sorts all rows through
  the generic evaluator. Needed: top-k heap for ORDER BY … LIMIT, vectors
  in contiguous per-column blocks, then the page store (stage 6). Binding
  assumes one table; stage 4 needs a list of sources → select.c first.
- perf/results.csv: no numbers yet (benchmarks not run).
- Most informative idea next: contiguous vector block + SIMD + top-k heap,
  measured against the current generic scan.
- Plan for the next 10 iterations:
  1. Stage 3 leftovers: CREATE/DROP VECTOR INDEX (flat), minidb_methods,
     INSERT … SELECT.
  2. select.c with a source list → stage 4 (joins, subqueries, UNION, CTEs).
  3. Stage 5: UPDATE/DELETE, constraints, CREATE INDEX, ALTER TABLE.
  4. First bench run into perf/results.csv; top-k heap for ORDER BY LIMIT.
  5. Write the stage 6 storage design (pages, COW B-tree, meta pages) in
     docs/ARCHITECTURE.md before coding it.

## Done items moved out of PROGRESS.md (2026-12-18)
- Stage 4 joins: FROM list (FromItem: alias, INNER/LEFT/CROSS/comma,
  ON, USING), t.col, t.*, self-joins, ambiguous_column with hint. Joins
  build a "wide row" (each source's values + rowid) so eval/group/sort
  code is unchanged; one table still reads rows in place (src/scan.c).
- INSERT … SELECT via RowSink (select.c streams result rows to a sink:
  output, or the insert buffer). Temporary tables (read_vectors,
  minidb_methods) live in db->temps until the statement ends.
- Refactor: exec.c (901 lines) split into exec.c (statements), bind.c,
  select.c, tablefunc.c (read_vectors), vindex.c, methods.c (registry);
  shared executor header exec_int.h. Results identical (1662/2432).
- Stage 3 at 100%: CREATE VECTOR INDEX … METRIC … [USING] [WITH (…)],
  DROP INDEX, method "flat" (exact scan, keeps no data), minidb_methods,
  MINIDB_VECTOR_INDEX picks the default. Index is not used by the planner
  yet (search is still a full scan + sort).
- Reflection 1: tools/fuzz.sh (mutates public test SQL, runs minidb-check,
  saves problems to fuzz-crashes/): 5 min, 17469 runs × 40 statements,
  0 problems. Full checking run clean.
- Refactor: parser.c split into parse_expr.c (expressions) and parser.c
  (statements) with parse_int.h; results identical (1654/2432).

## Reflection 2
2026-12-18 19:15 CET, reflection 2 (10 commits after reflection 1).
- Deep checks: full checking run clean (0 sanitizer reports); fuzzer
  150 s (7549 runs) and 8 min (24545 runs × 40 statements) after the
  parser grew: 0 problem inputs.
- Biggest gains: the RowSink interface (a SELECT pushes rows to any
  consumer) unlocked INSERT … SELECT, subqueries, compounds, FROM
  subqueries and CTEs; the "wide row" join design left eval/group/sort
  untouched. Stage 4 went 50 → 307/307 in five commits. Nothing wasted;
  the exec.c split paid for itself at once.
- Recurring risk: binding mutates the AST (e->name, alias copies, USING
  turned into ON) and correlated subqueries re-bind per outer row. It
  works (bind is idempotent) but is fragile; a bound plan separate from
  the AST would fix it and also speed up correlated subqueries.
- Design vs later stages/speed: rows are malloc'd blocks in a Vec, joins
  are nested loops, CTEs are materialized (outer LIMIT cannot stop a
  recursion; capped at 1M rows), vector search still sorts every row
  through the generic evaluator. Stage 6 (page store) must keep the
  table API (scan/insert/replace/delete by row) so these stay unchanged.
- perf/results.csv: still empty. bench.py can now load data (INSERT …
  SELECT from read_vectors works), so the next speed session can start.
- Most informative idea: contiguous vector block + top-k heap for
  ORDER BY vec_distance(…) LIMIT k, measured against today's full sort.
- Plan for the next 10 iterations:
  1. Stage 5 constraints: NOT NULL, UNIQUE, PRIMARY KEY, DEFAULT, CHECK,
     INTEGER PRIMARY KEY (rowid alias), INSERT OR IGNORE/REPLACE.
  2. Stage 5: CREATE [UNIQUE] INDEX (enforces uniqueness; later used for
     lookups), ALTER TABLE ADD COLUMN / RENAME TO.
  3. Top-k heap for ORDER BY … LIMIT k; first bench baseline.
  4. Stage 6 design in docs/ARCHITECTURE.md, then file + transactions.
  5. Bound plan separate from the AST (bind once per statement).
- Stage 4 subqueries: scalar, [NOT] IN (SELECT), [NOT] EXISTS, FROM
  (SELECT …) AS x, correlated (Expr.depth; EvalCtx.parent/scope chain;
  binding marks Select.correlated). Uncorrelated results are cached per
  statement (Select.cache); correlated ones re-run (and re-bind) per row.
- Stage 4 compounds (src/compound.c): UNION [ALL]/INTERSECT/EXCEPT,
  left-associative; a wrapper Select holds ORDER BY/LIMIT (by column
  number or first-core name) for the combined rows.
- Stage 4 at 100%: VALUES (statement, FROM, subquery, compound core;
  columns column1…), WITH [RECURSIVE] (parse_query; db->ctes scope
  stack; CTEs materialized once per statement into temp tables; recursive
  = anchor UNION [ALL] step over the last round's rows, honours the CTE's
  LIMIT, stops with too_complex above 1M rows since the outer LIMIT
  cannot end it — rows are materialized, not streamed).
- Stage 5: UPDATE … SET … [WHERE] and DELETE FROM … [WHERE] (exec.c):
  all new values computed from the old rows, new row blocks built, then
  swapped (a failure changes nothing); DELETE resets last_rowid to the
  largest remaining rowid (SQLite reuses it). Fuzzer 150 s: 0 problems.
- Stage 5 constraints (src/constraint.c): column/table PRIMARY KEY,
  UNIQUE, NOT NULL, DEFAULT, CHECK parsed (texts of DEFAULT/CHECK stored
  in the Table, re-parsed and bound once per statement); INTEGER PRIMARY
  KEY = rowid alias (Table.ipk; NULL → largest+1; non-integer →
  datatype_mismatch). INSERT/UPDATE check all new rows before storing.
  Uniqueness = linear scan (skipped when the rowid is above every rowid
  so far and there are no other keys). INSERT … WITH … SELECT parses.
  200k-row INSERT…SELECT into an IPK table: 0.55 s.

## Done items moved from PROGRESS.md (2026-12-18 22:00)
- Stage 5 CREATE [UNIQUE] INDEX [IF NOT EXISTS] (src/index.c): unique
  index = named enforced key in Table.keys (existing rows checked by
  sorting); plain index only recorded in Table.indexes (planner does not
  use indexes yet). One namespace with vector indexes; DROP INDEX drops
  either kind.
- Stage 5 INSERT OR IGNORE/REPLACE, REPLACE INTO (OR ABORT/FAIL/ROLLBACK
  act as ABORT): cons_check marks dropped new rows (skip) and older rows
  a REPLACE deletes (gone); REPLACE fills NULL into NOT NULL with the
  DEFAULT. changes = rows inserted (SQLite counts replaced new rows too).

## Reflection 3 (moved from PROGRESS.md)
2026-12-18 20:16 CET, reflection 3 (10 commits after reflection 2).
- Deep checks: full checking run = fast run (2261/2432), 0 sanitizer
  reports; unit tests (foundations, pager, btree, codec) pass with ASan;
  fuzzer 200 s (8023 runs × 40 statements) + 380 s (16591 runs): 0
  problems.
- Biggest gains: one shared check function (cons_check) for INSERT,
  UPDATE, ADD COLUMN and OR IGNORE/REPLACE took stage 5 from 273 to 432
  in four commits; copy-on-first-write tables (Row.refs) gave
  transactions in ~100 lines. Waste: none big; an ADD COLUMN bug (rows
  clashing with themselves on UNIQUE keys) was only found by a manual
  edge-case script — keep writing those for every feature.
- Recurring risks: uniqueness is a linear scan per new row (O(n²) bulk
  loads into UNIQUE tables); output.c prints a statement's line before the
  statement returns, which breaks durability once commits exist (fix in
  store step); binding still mutates the AST.
- Design vs later stages/speed: the storage design (COW pages, B+tree,
  two meta pages, free pages found at load) fits branches (stage 10).
  Loading every table at open costs time on big databases (benchmarks
  include open): measure, then consider memory-mapped vector extents.
  Search is still a full sort through the generic evaluator.
- perf/results.csv does not exist yet: no benchmark has ever run. The
  next session (speed, from 2026-12-19 01:51) must start with a baseline.
- Most informative idea: contiguous vector block + top-k heap; for
  storage, change sets vs. table rebuild at commit (measure both).
- Plan for the next 10 iterations:
  1. store.c (rebuild dirty tables) + print after commit → persistence
     and crash tests.
  2. Change sets per commit; measure single-row INSERT on a 100k table.
  3. Vector index definitions and plain indexes survive reopen.
  4. Hash index for UNIQUE keys and rowid lookups.
  5. Speed session: bench baseline, top-k heap, SIMD distance.
- Stage 5 at 100%: ALTER TABLE ADD [COLUMN] (src/alter.c: constant
  DEFAULT only, no PK/UNIQUE, NOT NULL needs a default when rows exist,
  CHECK verified on existing rows, rows rebuilt) and RENAME TO (vector
  indexes follow). RENAME COLUMN / DROP COLUMN not done.
- Stage 6 BEGIN [DEFERRED|IMMEDIATE|EXCLUSIVE] [TRANSACTION], COMMIT/END,
  ROLLBACK in memory (src/txn.c): catalog map saved at BEGIN; a table is
  copied before its first change (rows shared via Row.refs, schema deep
  copied); vector indexes copied at BEGIN; input ending in a transaction
  rolls it back. Also fixed: ADD COLUMN on a table with UNIQUE keys
  clashed each row with itself.
- Stage 6 storage design (docs/STORAGE.md), the pager (src/pager.c:
  4096-byte pages, two FNV-checksummed meta pages, newest valid wins) and
  the COW B+tree (src/btree.c), both unit-tested, not wired in yet.
- Stage 6 at 100% (117 -> 288): src/store.c wires pager/btree/codec in.
  Catalog record (rowid 1 of the catalog tree = pager root): tables
  (columns, decl types, NOT NULL, DEFAULT/CHECK texts, ipk, last_rowid,
  keys, plain indexes, row-tree root) + vector index defs (vindex_encode/
  decode). Open loads all rows (bt_scan with mark, then pager_load_done).
  db_execute commits after every successful non-SELECT statement outside
  a transaction and at COMMIT; output lines are held until out_flush
  (after the commit). Commit failure → io_error.
- Stage 6 change sets (store.c): per committed tree a snapshot of its
  Row pointers (sorted by rowid, holding refs); commit diffs a dirty table
  against it → insert/replace/delete changes, applied copy-on-write to the
  old tree when ≤ n/4+16, else full rebuild. Tables are kept sorted by
  rowid at commit. 99 single-row statements on 100k rows: 1.98 s → 0.25 s;
  file 7.3 MB → 3.7 MB. Random file-vs-memory check (150 seeds, checking
  build): 0 mismatches.

## Reflection 5
2026-12-18 22:02 UTC, reflection 5 (16 commits after reflection 4).
- Deep checks: full checking run 2432/2432, 0 reports; fuzzer 480 s
  (31015 runs × 40 statements, now with stage 7 snippets): 0 problems;
  SQL regression files and unit tests pass in ASan. (A first fuzz run
  died after 3 min because minidb-check was rebuilt under it.)
- Biggest gains: the first benchmark run. It showed vec_exact at 1 s per
  query because vector('…') was parsed for every row; caching constant
  calls (5.19 → 0.076 s), AVX2 distances, top-k heap and dropping the
  per-call aggregate check brought it to 0.027 s. Stage 7 went from
  nothing to working embed() for both models, checked against numpy
  references written in tools/. Waste: none notable; measuring with
  `--only` per group keeps each check under a minute.
- Recurring: none new. Visit-order SQLite behaviours remain the known
  class (probe against Python sqlite3).
- Design vs later stages: stage 8 needs window functions, FTS5 virtual
  tables and a planner that recognises indexed searches inside CTEs;
  the Collector/top-k path is the place for "ORDER BY rank LIMIT k".
  The tokenizer interface (tokenizer.h) is ready for BPE/Unigram kinds.
  pk_lookup (11 s) and join3 (timeout) show the missing planner: no
  index or rowid access paths at all yet.
- perf/results.csv has one full quick run (baseline); no trend yet.
- Most informative idea next: a real vector index (IVF or HNSW) in an
  exploration session; for build sessions, rowid/index lookups.
- Plan for the next 10 iterations:
  1. Rowid lookups (WHERE ipk = …) and equality lookups via CREATE INDEX.
  2. Index nested-loop join on equality (join3), then GROUP BY speed.
  3. Stage 9: minidb_schema, --describe (models, generated columns).
  4. Stage 8: window functions row_number/rank/dense_rank.
  5. Stage 8: FTS5 (unicode61, trigram), MATCH, bm25, highlight.

## Reflection 8 (moved from PROGRESS.md 2026-12-19)
2026-12-19 01:10 UTC, reflection 8 (13 commits after reflection 7).
- Deep checks: full checking run 2432/2432 (this run, after branches);
  fuzzer 600 s with branch statements and unittests/sql in the corpus:
  16188 runs × 40 statements, 0 crashes, sanitizer reports or timeouts.
- Biggest gains: stage 10 started (in-memory branches, rows shared),
  stage 9 polish (hint on every error, FORM typo, DROP INDEX names), and
  UPDATE/DELETE through access paths (2.8 → 0.44 s). Waste: a speed step
  chased a quick vec_exact gap (0.029 → 0.035 s) that was code placement:
  callgrind showed equal instructions. For timings under ~50 ms, compare
  callgrind instruction counts first, then decide whether to profile.
- Recurring: nothing failing. Quick vec_exact (5 queries) is dominated by
  a first-query warm-up after bulk inserts (7–9 ms vs 4.5 ms later).
- Design vs later stages: loading every table at open will not scale to
  100 file branches → per-branch lazy loading, deferred page frees while
  branches share pages (plan in docs/STORAGE.md). FTS5 is still missing,
  so keyword/hybrid benchmarks score nothing; it is the largest gap.
- perf/results.csv: runs alternate between 2.10 and 2.30 GHz machines.
- Most informative idea next: contiguous aligned vector block per column
  (warm-up, SIMD, mmap) and IVF in the exploration session (from 16:51).
- Plan for the next 10 iterations:
  1. Branches in files (STORAGE.md plan); kill -9 and reopen on a branch.
  2. FTS5 tables (unicode61), MATCH, bm25/rank, highlight; then trigram.
  3. Hybrid plan: CTE LIMIT queries as indexed searches.
  4. Contiguous vector block per column, measured on all vec_* benches.
  5. Exploration session: vector_index ivf (then hnsw), int8 BERT.

## Reflection 9 (moved from PROGRESS.md 2026-12-19)
2026-12-19 05:10 UTC, reflection 9 (28 commits after reflection 8, many
of them docs/progress).
- Deep checks: full checking run 2432/2432; fuzzer 540 s (corpus incl.
  the new fts_index / affinity SQL files): 13192 runs × 40 statements,
  0 crashes, sanitizer reports or timeouts.
- Biggest gains: FTS5 complete for SPEC (tables, MATCH, bm25/rank,
  highlight) with random diffs against SQLite at every step; the posting
  index (keyword 1.0 → 0.045 s) and automatic indexes on temp tables
  (hybrid 0.9 → 0.23 s). Random probes against sqlite3 keep finding real
  gaps outside the public tests (temp-column affinity, UNION order):
  write a probe for every area touched. Waste: little; one false start
  measuring hybrid with a binary that could not find the models.
- Recurring: none failing. Design gap found: temp tables had no SQLite
  column affinity; now carried by RowSink.aff (compounds still none).
- Design vs later stages: keyword search now scans candidates per query;
  `ORDER BY rank LIMIT k` still scores every candidate (fine at 20k docs,
  the full bench has 200k). Branches in files are the largest open SPEC
  item (stage 10); vector search is still a flat scan (no IVF/HNSW).
- perf/results.csv: no drift on the 2.10 GHz machine; vec_* within noise.
- Most informative idea next: IVF in the exploration session (16:51), and
  a contiguous vector block per column.
- Plan for the next 10 iterations:
  1. Branches in files (STORAGE.md plan), started at the start of a run.
  2. Keyword top-k: block-max / WAND over postings for ORDER BY rank LIMIT.
  3. Hybrid: check the full-size hybrid bench (200k docs) for hot spots.
  4. Exploration session: vector_index ivf (then hnsw), int8 BERT.
  5. Aggregate ORDER BY (`group_concat(x ORDER BY y)`); more sqlite3
     probes (window and GROUP BY probes: equal).

## Reflection 10 (moved from PROGRESS.md 2026-12-19)
2026-12-19 06:22 UTC, reflection 10 (11 commits after reflection 9).
- Deep checks: full checking run 2432/2432; fuzzer 540 s: 15475 runs × 40
  statements, 0 problem inputs.
- Gains: SQL breadth checked by a sqlite3 probe per feature (aggregate
  ORDER BY, string_agg, argument counts, t('q'), 8 window functions,
  named windows: ~4000 random queries, 0 differences). Waste: two speed
  steps without gains (keys-first top-k, -O3): timing noise (±20%) hides
  changes under ~10%, and the flat scan is bound by bytes, not
  instructions.
- Recurring: none failing. Probes keep finding real gaps (sum(a, b) was
  accepted silently): every new function gets a bind-time argument check.
- Design vs speed goals: vector search is still a flat scan over row
  blocks; quick numbers cannot show small wins. Next speed work must cut
  bytes (contiguous f32/f16 block, IVF) and be measured with many queries
  (200-query script, medians of 5), not the 30-query quick bench.
- perf/results.csv: no drift (2.10 and 2.30 GHz machines alternate).
- Plan for the next 10 iterations:
  1. Branches in files (STORAGE.md plan), started at the start of a run.
  2. Keyword top-k: block-max / WAND over postings for ORDER BY rank LIMIT.
  3. Exploration session (16:51): vector_index ivf, contiguous vector block.
  4. Aggregates OVER (…) and explicit frames; `OVER (w ORDER BY …)`.
  5. Stage 9: minidb_schema in creation order (needs a stored sequence).

## Done entries moved from PROGRESS.md (2026-12-19 23:30 UTC)
- Stage 7: embed() purpose prompts from config_sentence_transformers.json
  (tools/probe_prompts.py); tensors under a `bert.` prefix accepted.
- Vector top-k pushdown (vecscan.c scan_vec_topk): distances in one loop
  on all cores, only rows that can reach the first k go on; full
  vec_index_query 6.5 -> 2.6 s, vec_exact 0.60 -> 0.27 s, hybrid -> 1.4 s;
  tools/probe_vec_topk.py. sum/total/avg with SQLite's KBN summation.

## Reflection 20 (moved from PROGRESS.md)
2026-12-19 22:25 UTC, reflection 20 (21 commits after reflection 19;
exploration session).
- Deep checks: full checking run 2579/2579, sql_regress 68/68, probes
  (vec_index, vector_scan, filter_scan, semi, fts_topk with DML in both
  builds, index, range, dml, branch_file, point; tokdiff 12000 texts)
  equal. Fuzzer 600 s: 13036 runs, 1 problem: a 100 KB text over a 300 x
  300 join made a 9 GB output line (OOM abort); now too_complex past 512
  MB (output_limit.sql).
- Gains: keyword 3.5x (pair postings, prefix bitmap, scoring from counts,
  one parse per statement), vec_filter1 -30% (selective WHERE reads the
  int8 copy), vec_index_insert -45% (commit skips unchanged rows as
  pointers), potion -40% (ASCII tokenizer table, AVX2 sums), a real FTS
  bug (`col MATCH 'a NOT b'`). Waste: bm25 quotient table, f32 layernorm,
  inlined int8 loop, prefetch distances (measured, dropped). Mistake: the
  running top-k pushed with a heap sized by LIMIT (near INT64_MAX):
  sql_regress caught it one commit later -> run sql_regress before every
  commit, not only tests/run.py.
- Recurring/design: scans of copies are memory-bound (fewer bytes beat
  faster kernels); per-statement work (~12k instructions per point
  lookup, ~45% lexer + parser) bounds the lookup benchmarks; range
  aggregates read scattered rows (446 us each, Ideas). Statement output
  is buffered whole by design (errors replace it): hence the cap.
- Trend: nothing slower (same-machine runs); the machine's speed varies
  by ~30% across hours.
- Next 10 iterations: 1. build session from 00:35: hidden-test risks of
  stages 8-10 (SPEC lists, probes vs sqlite3); 2. range aggregates from
  column copies; 3. first embed() (~21 ms); 4. persist vector copies;
  5. per-statement overhead (lexer/parser).

## Reflection 21
2026-12-19 23:45 UTC, reflection 21 (13 commits after reflection 20;
exploration session).
- Deep checks: full checking run 2579/2579, sql_regress 72/72, fuzzer
  600 s twice (14774 and 12621 runs, 0 problems), tools/fuzz_file.py
  (damaged files, 700 runs, 0), 20 extra kill-crash configs (240
  rounds), ~60 pathological inputs: found and fixed stack overflows
  (100000-term `+` chain, 50000-OR MATCH, 20000 nested subqueries, 3000
  CTE chain) and memory exhaustion (doubling texts, sorted 3-way joins).
- Gains: query embedding -35% (helpers spin instead of sleeping, small
  products split), sq8 far/near candidate pass -20% (code sums, 2 dots,
  whole-row prefetch); hybrid full 0.39-0.42 -> 0.28 s. Waste: fused
  Q/K/V (-2%), 4-bit pause threshold 1/8 (noise). Measuring 10% effects
  needs 5+ alternations of a clocked inner loop: the machine drifts 20%
  within minutes.
- Recurring/design: recursion over trees is the crash source; every
  tree the parser builds is now bounded (height, query depth, balanced
  fts chains). The candidate pass runs at ~half the kernel's
  microbenchmark speed (heap/candidate bookkeeping, 4-bit blocks).
- Trend (perf/results.csv, same machine): nothing slower; pk_lookup
  0.17-0.30 s across runs is noise (alternated: equal).
- Next 10 iterations: 1. build session from 00:35: hidden-test risks of
  stages 8-10 (SPEC lists, probes vs sqlite3); 2. first embed() (~19 ms);
  3. int8 weights with bf16 activations (Ideas); 4. range aggregates;
  5. per-statement overhead (lexer/parser).

## Done entries moved from PROGRESS.md (2026-12-20 10:30 UTC)
- Exploration embed: method bert_amx (src/amx.c): linear layers and
  attention on AMX bf16 tiles, new default where the CPU has AMX; full
  embed_docs_minilm 55.9 -> 7.0 s, embed_query 5 -> 2 ms; stage7 worst
  cosine 0.99997. Also AVX2 layernorm (17% of the AMX path).
- Exploration vector_scan: method sq8 (src/vcache.c), int8 copies with
  rigorous distance bounds, exact re-rank; new default: full vec_exact
  0.264 -> 0.148 s, hybrid 1.83 -> 1.33 s; probe_vec_index --area
  vector_scan. Fixed on the way: caches keyed by Row pointer (vcache,
  ivf) could see a reused address as unchanged; they now hold Row.refs.
- Exploration vector_index: method ivf (src/ivf.c), exact clustered
  search, now the default: full vec_index_query 2.89 -> 0.126 s, filter50
  0.98 -> 0.051 s, build 0.64 s; tools/probe_vec_index.py (== flat).

## Reflection 22 (moved from PROGRESS.md)
2026-12-20 08:40 UTC, reflection 22 (16 commits after reflection 21;
build session).
- Deep checks: full checking run 2579/2579, fuzzer 600 s (13885 runs, 0
  problems), fuzz_file 150 damaged files (0), probe_crash_branch 12 kill
  rounds (0), test_all_methods 16 methods all 648/648.
- Gains: one-sync commits (single_inserts -27%), first embed() (minilm
  -10%, potion -60%), robustness (disk full, unopenable paths). Waste:
  three measured no-gain tries (GELU rcp14, IVF gather prefetch, THP).
- Recurring/design: this machine is memory-bandwidth bound (~10 GB/s
  copy on 2 cores): weight packing, the IVF gather and far vector queries
  all sit at the DRAM limit, so gains now come from reading fewer bytes
  (residual 4-bit codes, PCA-ordered early stop), not from more compute.
- Hybrid parts (200k docs, 30 queries, one process): full 9.7 ms =
  vector top-50 ~7 ms (far queries read every int8 code) + embed 1 ms +
  keyword 0.3 ms + join ~1 ms.
- Trend (perf/results.csv, 2.30 GHz full runs): nothing slower; hybrid
  0.28-0.42 s and pk_lookup 0.17-0.30 s are noise.
- Next 10 iterations: 1. hidden-test probes for stages 8-10 (snippet()
  and porter are not in SPEC: left out); 2. fused argmax in the IVF
  build; 3. load_rows parsing (lexer 17%, reader 8%, strtod 14%);
  4. exploration from 2026-12-21 00:05 UTC: residual 4-bit codes;
  5. docs at the end of each run.

## Done entries moved from PROGRESS.md (2026-12-20 11:50 UTC)
- Exploration evening (2026-12-19 19:50-22:10, full bench before -> after,
  same machine): vec_exact 0.141 -> 0.051 s (bulk INSERT codes the int8
  copy; 4-bit first filter on VNNI; VNNI int8 kernel), vec_filter1 0.048
  -> 0.027 s (selective WHERE reads the existing copy), vec_index_insert
  0.107 -> 0.058 s (commit compares unchanged rows as pointers), keyword
  0.092 -> 0.026 s (pair postings for phrases, prefix bitmap, one-term /
  flat-OR scoring from counts, shared parse), embed_docs minilm 6.4 ->
  5.3 s (64-byte aligned AMX buffers, ~512-row batches), potion 0.064 ->
  0.045 s (ASCII tokenizer table, AVX2 row sums). Fixed: `col MATCH 'a
  NOT b'` dropped rows holding b in another column (fts_col_not.sql);
  a huge LIMIT overflowed the keyword heap (limit_huge.sql caught it).
- Exploration filter_scan: method columns (src/colcache.c), contiguous
  numeric column copies for WHERE's leading `col op number` terms (scans,
  vector top-k, semi-join list); new default: full vec_filter1 0.25 ->
  0.044 s, hybrid 0.98 -> 0.68 s; tools/probe_filter_scan.py.
- Robustness, build session start (2026-12-20 00:00-00:10): a PATH that
  cannot be opened answers io_error per statement (exit 0, as SPEC);
  a commit that cannot be written (disk full) changes nothing (Db
  reopened from the file); embed() splits [CLS]/[MASK]/... written in
  the text as HF tokenizers; tools probe_disk_full.py,
  probe_crash_branch.py (kills on a branch: 0 problems).
- Robustness (2026-12-19 22:30-23:30): limits that answer too_complex
  instead of crashing or exhausting memory: output 512 MB, text/blob 256
  MiB, statement memory 1.5 GB, queries nested 200 (parser) / 400
  (running), expression height 1000 incl. operator chains (100000 `+`
  overflowed the stack); MATCH chains past 64 operands built balanced
  (50000 ORs overflowed; results and bm25 = SQLite). New checks:
  tools/fuzz_file.py (damaged files: 560 runs, 0 problems), 20 extra
  kill-crash configs (240 rounds ok), ~60 pathological inputs in both
  builds. Speed: sq8 int8 dots with stored code sums (2 vpdpbusd per 64
  dims) + whole-row prefetch of 4-bit survivors (candidate pass far
  8.8 -> 6.9 ms, near 3.1 -> 2.4 ms).

## Reflection 23 (moved from PROGRESS.md)
2026-12-20 11:50 UTC, reflection 23 (32 commits after reflection 22;
build session, all public tests passing: speed and robustness).
- Deep checks: full checking run 2579/2579, sql_regress 78 ok, unit
  tests ok, test_all_methods 16 methods 648/648, difftest 8640 queries
  0 differ, fuzzer 600 s (12870 runs, 1 problem: a 30 s timeout, fixed
  by the embed() result cache), lexer old/new 5.9M tokens 0 differ.
- Gains: load_rows ~0.95 -> ~0.61 s in four measured steps (literal rows
  without Expr nodes, exact parse_double, enc_value in place, lexer
  table); embed() result cache (hybrid -13% honestly from repeats, the
  timeout input 13 -> 3.7 s); embed pool robust to a busy core (4-8 ->
  1.2-2.2 ms per embed under load); earlier in the run errors limited
  to the SPEC codes, SQLite numeric edges, CREATE TABLE AS, pwritev.
  Waste: fmt_i64 two-digit printing (-2.5%: below the bar), AMX kernel
  layout probes (no change; recorded as an embed exploration idea).
- Recurring: none in the tests. Timing noise (±25%) needs instruction
  counts (callgrind) or 3-5 alternations for every speed decision.
- Design: per-statement overhead ~11k instructions (pk lookup), half in
  parse/bind; AMX products at 30-40% of the TDPBF16PS peak are the next
  big embed lever (brgemm-style kernel), far vector queries the next
  big search lever (residual 4-bit codes).
- Trend (perf/results.csv, same machine): since 2026-12-19 23:30
  vec_exact 0.053 -> 0.038, keyword 0.035 -> 0.024, hybrid 0.28 -> 0.21,
  embed_docs minilm 5.1 -> 4.6, load_rows 1.10 -> 0.64 s; nothing slower
  beyond noise (group_by / index_lookup swing ±40% between runs).
- Next 10 iterations: 1. explore from 2026-12-21 00:05 UTC: residual
  4-bit codes; 2. then an AMX brgemm kernel (embed exploration);
  3. malloc per row in row_new/make_cell (load_rows ~10%); 4. a SELECT's
  embed(col) over many rows batched like INSERT (single texts run ~2.5x
  slower than batches); 5. docs at the end of each run.

## Reflection 24 (moved from PROGRESS.md)
2026-12-20 13:12 UTC, reflection 24 (11 commits after reflection 23;
build session).
- Deep checks: full checking run 2579/2579 (fresh minidb-check), unit
  tests and sql_regress ok, fuzzer 600 s (13295 runs, 0 problems),
  probes (vec_index 9 seeds, filter_scan, range, index, point, join,
  semi, dml, colagg, aggregates) and difftest 0 differ.
- Gains: measuring phases with rdtsc found two cheap big wins in ivf
  (qsort of ~900 list bounds = 25% of a query; rows read one at a time =
  half of the member loop); embed() batching wherever a statement
  embeds many texts; exact index slices (no WHERE test).
  Waste: a stale minidb-check once (rebuild before every checking run);
  pk rowid exactness (-2.6%, not kept).
- Lesson: per-phase rdtsc counters on a temporary instrumented build give
  stable relative numbers on this noisy machine (compare phases within
  one run); callgrind for instruction counts; bench only to confirm.
- Next 10 iterations: 1. explore from 2026-12-21 00:05 UTC: residual
  4-bit codes (far vector queries: hybrid, vec_exact); 2. AMX brgemm
  kernel (embed_docs); 3. GROUP BY per-row cost (~970 instructions);
  4. index-ordered column copies for range aggregates; 5. docs at the
  end of each run.

## Done entries moved from PROGRESS.md (2026-12-20 14:50 UTC)
- Build session (2026-12-20 08:45-09:50 UTC): embed_docs_minilm 5.38 ->
  4.65 s (polynomial GELU, cubic softmax exp, K transposes, fused
  residual+LN); embed_docs_potion 0.042 -> 0.027 s (2 threads, f32 sums,
  word-wise hash, SQL text by memchr); vec_index_build 0.27 -> 0.22 s
  (argmax in the AMX write-back); load_rows -6% (lexer switch); ints
  without printf; SQL: CREATE TABLE AS, IS [NOT] DISTINCT FROM, LIMIT
  datatype mismatch, MATCH checked at bind, window misuse code.
- Speed, build session (2026-12-20 08:00-08:45 UTC): commits sync once
  (the meta page lists the pages written with checksums, checked at
  open; single_inserts 1.46 -> 1.07 s); first embed(): tokenizer thread,
  transposed tile packing, potion rows in place (fresh-process embed()
  minilm 17.2 -> 15.5 ms, potion 22.6 -> 8.7 ms). Measured, not kept:
  GELU rcp14 (-2.8%), IVF gather prefetch, THP/MAP_POPULATE.

## Reflection 25 (moved from PROGRESS.md)
2026-12-20 13:12 UTC, reflection 24 (11 commits after reflection 23;
build session).
- Deep checks: full checking run 2579/2579 (fresh minidb-check), unit
  tests and sql_regress ok, fuzzer 600 s (13295 runs, 0 problems),
  probes (vec_index 9 seeds, filter_scan, range, index, point, join,
  semi, dml, colagg, aggregates) and difftest 0 differ.
- Gains: measuring phases with rdtsc found two cheap big wins in ivf
  (qsort of ~900 list bounds = 25% of a query; rows read one at a time =
  half of the member loop); embed() batching wherever a statement
  embeds many texts; exact index slices (no WHERE test).
  Waste: a stale minidb-check once (rebuild before every checking run);
  pk rowid exactness (-2.6%, not kept).
- Lesson: per-phase rdtsc counters on a temporary instrumented build give
  stable relative numbers on this noisy m## Reflection (latest only; older ones in docs/history.md)
2026-12-20 14:50 UTC, reflection 25 (12 commits after reflection 24;
build session).
- Deep checks: full checking run 2579/2579 (fresh minidb-check), unit
  tests and sql_regress (86) ok, all 16 methods ok, fuzzer 600 s (14268
  runs, 0 problems); probes constraints (8 seeds), txn, dml, colagg (11
  seeds), aggregates, branch_file, difftest and mutdiff (6 seeds) 0
  differ.
- Gains: range 3.3x (slice aggregates from the column copies); mutdiff
  (public tests with mutated literals vs sqlite3) found GROUP BY N and
  the max-rowid case. Waste: commit 2895edd (next rowid as SQLite) put
  an O(rows) rowid-order check into every INSERT statement; load_rows
  went 0.65 -> 3.2 s and nobody measured it for ~2 hours (found by
  chance in a bench setup). Fixed (O(1) when nothing was deleted).
- Lesson: correctness fixes in per-statement or per-row paths (INSERT,
  constraints, scans) get a quick timing too (tools/sql_parts.py or
  tests/bench.py --only load_rows,single_inserts), not only speed work.
- Far vector queries (hybrid) are memory-bound in the int8 pass (~9 ms
  of ~10 ms per query): only fewer bytes per row help (explore item).
- Next 10 iterations: 1. explore from 2026-12-21 00:05 UTC: residual
  4-bit codes (hybrid's far queries); 2. GROUP BY reading the column
  copies (group_by 0.26 s); 3. index-ordered copies if range aggregates
  still dominate; 4. more mutdiff seeds / stages; 5. docs each run.

## Reflection 26 (moved from PROGRESS.md)
2026-12-20 15:45 UTC, reflection 26 (10 commits after reflection 25;
build session).
- Deep checks: full checking run 2579/2579 (fresh minidb-check), fuzzer
  600 s (13662 runs, 0 problems), all 16 methods ok, sql_regress 87 ok; probes
  vec_index 7 seeds (dims 8/130/1000), vec_topk, filter_scan 5 seeds,
  colagg, aggregates, semi, index, join, difftest 0 differ; mutdiff with
  keyword/operator swaps (--ops) 8 seeds, ~41k statements: 0 differ but
  random rowids after 9223372036854775807.
- Gains: ivf list-ordered int8 copies (index queries -20..-30%
  in-process, build +7%), byte copies of small-integer columns for
  filters (vec_filter1 -26%), GROUP BY aggregate steps (-28%).
  Waste: four tries not kept (finger search in joins, 4-bit first for
  small filtered sets, deferred exact distances in ivf, full-row
  prefetch / AVX-512 int64 filter): each 10-20 min; the in-process
  alternating tools (tools/vec_parts.py, tools/sql_parts.py) decide
  faster than tests/bench.py on this noisy machine.
- Recurring: the int8 bounds are as wide as the gap between the 10th and
  ~50th nearest rows (ivf reads ~50-90 f32 vectors per query) and far
  queries read every int8 row: both want tighter codes per byte, i.e.
  the residual codes of the explore plan (codes of x - centroid fit the
  ivf lists naturally).
- Next 10 iterations: 1. explore from 2026-12-21 00:05 UTC: residual
  4-bit/int8 codes (hybrid far queries; ivf members); 2. GROUP BY per-
  query aggregate plan; 3. docs each run; 4. mutdiff/probes after every
  executor change.

## Reflection 27 (moved from PROGRESS.md)
2026-12-20 17:50 UTC, reflection 27 (10 commits after reflection 26;
build session).
- Deep checks: fuzzer 600 s (15023 runs, 0 problems), full checking run
  2579/2579, sql_regress 94 ok, all 16 methods ok, unit tests ok; probes
  window_agg (now with first/last/nth_value frames) 9 seeds, colagg (now
  with GROUP BY) 11 seeds, group_order 8 seeds, recursive, conflict,
  update_sub: 0 differ from SQLite except scan-order cases below.
- Gains: GROUP BY from column copies (group_by 2.4-2.6x), 4-bit pass 16
  rows at a time (vec_exact 5-15%), window frames and aggregate window
  functions, SQLite's tie order after a WHERE-driven GROUP BY sorter.
  Waste: ~40 min on a range_agg "regression" that callgrind could not
  see: an inline prefetch helper GCC did not inline (objdump showed no
  prefetch); check the object code when time and instructions disagree.
- Recurring: row order where SQLite's planner chooses (covering index
  scans skipped above 4096 rows; group_concat order follows them).
- Design: fits. Column copies now serve filters, slice aggregates and
  GROUP BY; text copies hold 8-byte prefixes, a base for text filters.
- Next 10: 1. explore from 2026-12-21 00:05 UTC: residual 4-bit/int8
  codes; 2. docs (USAGE windows done; ARCHITECTURE aggscan); 3. GROUP BY
  copies for two keys / WHERE prefilters (colcache_filter positions);
  4. mutdiff/probes after every executor change.

## Done entries moved from PROGRESS.md (2026-12-20 evening)
- Build session (2026-12-20 10:25-11:50 UTC), speed and robustness:
  load_rows ~0.95 -> ~0.61 s (INSERT literal rows as values, exact
  128-bit parse_double instead of strtod, enc_value in place, lexer
  class table; small-load instructions 1.68G -> 1.05G); embed() keeps
  recent results per model (fuzzer timeout 13 -> 3.7 s, hybrid -13%);
  embed pool waits only for helpers inside a job (busy core: 4-8 ->
  1.2-2.2 ms per embed). New checks: unittests/test_numparse (2.4M
  strings vs strtod), insert_literals.sql, embed_recent.sql.
- Build session (2026-12-20 09:50-10:25 UTC), correctness: error codes
  limited to the SPEC table (+ no_such_index); runtime type errors at the
  statement start; SQLite numeric edges (-9223372036854775809 real,
  -(9223372036854775808) integer, -0x8000000000000000 error, CAST text
  AS NUMERIC within 2^51, -2^63 reals stay real); new probes
  probe_numbers, probe_num_affinity, probe_cmp_affinity,
  probe_text_index (all 0 differ). Speed: pwritev page runs
  (vec_index_insert -10%), numeric compare fast path + no group hash
  without GROUP BY (range aggregates -20% instructions).

## Done entries moved from PROGRESS.md (2026-12-20 22:00 UTC)
- Build session (2026-12-20 14:50-15:45 UTC), speed: ivf list-ordered
  int8 copies (vec_index_query ~0.021 -> ~0.018 s), byte copies for
  small-integer filters (vec_filter1 0.027 -> 0.020 s), aggregate steps
  without the general path and direct operands (group_by -28%);
  mutdiff swaps keywords/operators and covers stage 6; tools
  vec_parts.py; four measured tries not kept (EXPERIMENTS).
- Build session (2026-12-20 13:15-14:50 UTC): SQLite edges found by the
  new tools/mutdiff.py (public SQL tests with mutated literals vs
  sqlite3): GROUP BY N names result column N, ORDER/GROUP BY integer
  terms only within 32 bits, random free rowids after rowid
  9223372036854775807; next rowid = largest + 1 as SQLite (and its load
  regression fixed: INSERT 1M rows 3.2 -> 0.32 s); speed: slice
  aggregates from column copies (range 0.18 -> 0.055 s), integer
  arithmetic fast path (GROUP BY -12% instructions), read_vectors 1 MB
  buffer; new probes probe_constraints, probe_txn, probe_crash_big,
  tools/sql_parts.py.
- Build session (2026-12-20 11:50-13:00 UTC), speed: ivf queries
  (heap of list bounds instead of qsort, row position from the list,
  full int8 prefetch, bf16 centroid pass with error bounds, rows that
  pass read in batches of 4): vec_index_query ~0.042 -> ~0.023 s,
  filter50 0.028 -> 0.012 s; embed() batched in UPDATE SET, INSERT
  VALUES and SELECT/INSERT ... SELECT (200 texts ~0.9-1.2 -> ~0.5 s);
  embed pool robust to a busy core; join3 -18% (dense rowid probe);
  range -39% and index_lookup -18% instructions (exact index slices
  skip the WHERE test).

## Reflection 28 (moved from PROGRESS.md)
2026-12-20 19:10 UTC, reflection 28 (14 commits after reflection 27;
build session).
- Deep checks: full checking run 2579/2579, fuzzer 600 s (20204 runs, 0
  problems), valgrind (memcheck) over stages 1-6: no errors; probes colagg (GROUP BY: 1-2 keys, text keys, numeric WHERE),
  range, group_order, branch_file, crash_branch, txn, dml, semi,
  filter_scan, point, strings, numbers, aggregates, difftest, funcdiff,
  mutdiff: 0 differ except known scan-order cases.
- Gains: aggregates from column copies now cover GROUP BY (1-2 integer
  keys, text keys), numeric WHERE filters and index slices in index
  order (group_by 0.27 -> 0.08 s, range 0.065 -> 0.035 s), VALUES rows
  without tokens (load 0.70 -> 0.52 s). Waste: five measured tries not
  kept (output batching, parse_double SWAR, f32 first embed, argmax
  chunks, 3 Lloyd rounds), ~15 min each; the in-process A/B tools
  decided them quickly.
- Recurring: SQLite's choice of representative row / scan order in
  edge cases (mixed int/real keys, covering scans of big tables).
- Design: the column-copy layer (colcache: kinds + numbers or text
  prefixes, ordered copies per index) is now the analytic engine; any
  further analytic speed belongs there (two-key text, DISTINCT, ORDER
  BY col LIMIT k from copies).
- Next: 1. explore from 2026-12-21 00:05 UTC: residual 4-bit codes
  (vector_scan); 2. keyword top-k pruning (block-max; NOT/prefix
  queries are 3-5x the others) as a later exploration; 3. docs.

## Done entries moved from PROGRESS.md (2026-12-21 00:30 UTC)
- Build session (2026-12-20 19:30-19:50 UTC), housekeeping: window.c out
  of select.c, vcache_scan.c out of vcache.c, ivf_search.c out of ivf.c,
  parse_ddl.c out of parser.c (internal headers select_int.h,
  vcache_int.h, ivf_int.h); behaviour, plans and timings unchanged.
- Build session (2026-12-20 15:50-19:30 UTC): window frames (ROWS/RANGE/
  GROUPS, offsets, EXCLUDE) and aggregates as window functions; the
  column-copy analytic paths: GROUP BY 1-2 integer keys or a text key,
  numeric WHERE filters, index-ordered copies for slice aggregates,
  ORDER BY numeric col LIMIT k (group_by 0.27 -> 0.08 s; 3-8x on such
  queries); DISTINCT via integer/text sets (2-2.5x); VALUES rows without
  tokens + SSE2 statement splitting (load 0.70 -> 0.51 s); 4-bit vector
  pass 16 rows at a time; ivf gather prefetch; SQLite's GROUP BY tie
  order; length() stops at NUL. Five measured tries not kept.

## Done entries moved from PROGRESS.md (2026-12-21 11:35 UTC)
- Explore session (2026-12-20 23:45 UTC-): stage 11 approximate search
  (ivf_probe: build-time recall curve, nprobe per target/filter depth,
  coarse-group candidates) kept as a method but no faster than the
  exact bounded walk on clustered data (EXPERIMENTS). Merged on the way:
  int8 copy before the ivf build (reopen walk 1288 -> 365 us), filtered
  top-k through the index from 5% (10% filter 0.121 -> 0.043 s), 16-bit
  column copies (0.1% filter 0.035 -> 0.011 s), parallel first fill of
  column copies (41 -> 25 ms); tools/vec_recall.py.
- Build session (2026-12-20 22:10-23:00 UTC): stage 13 collations done
  (NOCASE/RTRIM on columns, expressions, index and UNIQUE key columns;
  SQLite's collation rules in bind; collated covering walks in SQLite's
  index order; tools/collatediff.py 0 differ) -> stage13 1155/1155;
  stage 14: ./build.sh portable and MINIDB_THREADS (threads.c, no 8-thread
  cap) pass tests/edge.py; printf NULL when nothing appended. Speed
  steps: no-WHERE vector top-k skips per-row branches (scans ~6.5%);
  two tries not kept (4-bit seeded cut, Clinger fast path).
- Build session (2026-12-20 20:46-22:10 UTC), the new stages 11-13
  (SPEC and public tests arrived 2026-12-20): PRAGMA vector_recall +
  EXPLAIN naming index/method/target; parameters (literals at parse)
  and ./minidb --requests (params/many/prepare/run/close); savepoints
  (stack of catalog snapshots, Table.txn_level); printf/format (SQLite's
  digit generation and tie quirk reverse-engineered vs sqlite3), math,
  char/unicode/concat…; date/time functions (SQLite's julian-ms model);
  JSON functions + json_each/json_tree (also lateral FROM t,
  json_each(t.col)); RETURNING; upserts; views (catalog tables with
  view_sql, persisted). stage9 reserved words + table hints. New tools
  printfdiff/datediff/jsondiff: 0 differ. Stages 1-12 100%, stage13
  96.6% (COLLATE left). Speed: reserved-word check made cheap after a
  strlen regression; pk text path +2% instructions (parser state).

## Reflection 29 (moved from PROGRESS.md)
2026-12-20 23:00 UTC, reflection 29 (29 commits after reflection 28:
stages 11-14 build session).
- Deep checks: full checking run 6161/6161, fuzzer 600 s (16541 runs, 0
  problems), unit tests 11/11; mutdiff stages 1,2,4,5,6 and 13 0 differ
  (except sqlite-only/minidb-only names); collatediff, jsondiff,
  datediff, printfdiff 0 real differences; edge.py portable + threads ok.
- Gains: the new stages 11-13 went from 0 to 100% of the public tests in
  one session by rebuilding SQLite's behaviour per area with a
  differential tool each (printf, date, json, collate): every tool found
  bugs the public tests did not. Waste: two speed steps with nothing
  measurable (the 2-core machine's noise is ~10%, so <5% gains need
  callgrind or in-process A/B, not wall time).
- Recurring: SQLite's plan-dependent choices (which row represents a
  group, covering-index walk order) came back with collations; the
  collated walk now sorts by the key's collation like SQLite's index.
- Design: stage 14 memory (open 4 GB without reading it) conflicts with
  "load every table at open": tables must become B-tree pages read on
  demand (an mmap'd page cache with row decode on access), a storage
  exploration of its own; stage 11 needs approximate ivf (next session).
- Next: 1. explore session from 00:05 UTC: stage 11 approximate search
  (ivf nprobe from the target, calibrated at build; filters); 2. then a
  storage exploration for stage 14 memory; 3. prepared statements
  without parsing.

Done entries moved 2026-12-21 17:20 UTC:
- 2026-12-21 08:15 UTC: stage 15 (several processes) on a new storage
  layer: file format 2 (free list in the file, page births, fcntl locks,
  mmap reads, nothing walked at open), tables read when first used, only
  rewritten leaves after other processes' commits, change logs instead of
  snapshot arrays, exact page accounting with branches (PRAGMA
  integrity_check, tools/probe_procs.py: 115 random rounds, 0 problems).

## Reflection 30 (moved 2026-12-21 19:42 UTC)
2026-12-21 11:40 UTC, reflection 30 (stages 14-16 and the storage layer).
- Deep checks: full checking run 6388/6388, fuzzer 600 s (9774 runs, 0
  problems), 150 damaged files 0 problems, test_all_methods ok, unit
  tests ok, small_limits (processes, server, vector and change probes on
  40-row limits, with address and thread sanitizers) 0 problems.
- Gains: file format 2 made everything after it cheap (stored indexes,
  partial reads, server snapshots all rest on page births and pinned
  generations). The probes against a slower way of doing the same found
  every bug the public tests did not (last_rowid of a partial table, busy
  while an index is stored).
- Waste: exact answers at every recall target: far queries (hybrid
  benchmark, real text) read every row although 0.95 is asked for; a
  simulation in numpy took 30 minutes and showed 2% of the rows are enough.
- Design: fits. Weak spot: exec.c's execute() knows many special paths
  (point, keyed, cold, hub); keep new ones out of it.
- Next: 1. ivf_est; 2. full benchmarks + README; 3. keyword index in the
  file; 4. server commits; 5. edge-case SQL against sqlite3.

## Done entries moved 2026-12-21 21:05 UTC
- 2026-12-21 08:45 UTC: stage 16 (./minidb serve): hub.c, server.c,
  rows.c (row arrays shared by table versions), cacheset.c, store_write.c
  (docs/STORAGE.md "The server"). Bench quick: lookup 50 us median, 8
  clients 2-3x of one, commits 8 clients 1.8-3.5x. tools/probe_server.py
  clean with the thread and address sanitizers.

## Reflection 31 (moved 2026-12-21 22:15 UTC)
2026-12-21 19:42 UTC, reflection 31 (vector search with estimates, caches
kept up to date, clusters while loading, 8-bit text models, server).
- Deep checks: full checking run 6388/6388, fuzzer 600 s (12486 runs, 0
  problems), test_all_methods, arm64, probe_server with the thread
  sanitizer, probe_server_full: all clean.
- Gains: measuring recall itself (probe_recall.py) instead of trusting
  the public tests; simulating a method in numpy before writing it in C
  (int8 with cut-off outliers, found in an hour what had been dropped
  for accuracy two days before); a sampling profiler (tools/samples.py)
  and a small benchmark of one kernel, which showed that the write-back of
  the tiles' sums took longer than the products.
- Waste: medians of 3 on a machine that drifts by 20%: only alternating
  runs (tools/ab.py) and best times decide. Guesses about store forwarding
  and huge pages for batches, disproved by the kernel benchmark.
- Design: fits. A process that opens a large file and asks one question is
  now fast for rows, column indexes and vectors, not for keywords.
- perf/results.csv: no benchmark slower than a week ago; loading vectors
  12-30% slower on purpose (clusters).
- Next: 1. keyword index in the file; 2. README and documentation; 3.
  column indexes kept up to date row by row; 4. cheaper clusters while
  loading (two-level assignment); 5. edge-case SQL against sqlite3.

## Done entries moved 2026-12-21 23:25 UTC
- 2026-12-21 18:40 UTC: vector_scan method clusters, default
  (vclusters.c): exact searches without an index 9-24x faster, CREATE
  VECTOR INDEX after a load takes 20-40 ms; rows of large INSERTs in 2 MB
  chunks.
- 2026-12-21 17:10 UTC: vector search in files that were not read uses
  estimates and stored short codes (ivf_est_file.c, ivf_file.c: one process
  per query on 1M rows 27 -> 4.3 ms); index data stored when no input
  comes (db_idle). tools/probe_recall.py --file.
- 2026-12-21 16:35 UTC: caches kept up to date row by row (rowslots.c,
  ivf_sync.c, fts_build.c): search after one write in 200,000 rows: vector
  9-160 -> 0.8 ms, keyword 550 -> 0.65 ms; single UPDATE/DELETE without a
  pass over the rows. tools/probe_fts_change.py.
- 2026-12-21 15:35 UTC: ivf_est: filters tested inside the walk
  (ColTests), estimates from the lists' real means, relative to the middle
  of all centroids: recall groups below target 16 of 540 -> 1 of 720.
- 2026-12-21 13:20 UTC: vector_index method ivf_est (ivf_est.c, ivf_bits.c,
  ivf_walk.c, ivf_lists.c), default: approximate search below recall 1 that
  stops by an estimate of what is missing: hybrid 0.30 -> 0.074 s, vec1m
  r95/r99 a third faster; tools/probe_recall.py.
- 2026-12-21 11:20 UTC: large tables are not read whole any more: reads
  (cold.c: rowid terms, LIMIT, joins; blocks for one-time scans), vector
  and column indexes stored in the file (ivf_file.c, colidx_file.c),
  single INSERT/UPDATE/DELETE (cold_write.c). Fresh process on 1M rows:
  each about 5 ms (was 0.8-4 s). tools/probe_cold*.py, probe_vec_cold.py,
  small_limits.sh. exec.c and select.c split.
- 2026-12-21 10:30 UTC: stage 12 prepared statements keep their tree
  (prep.c, keyed.c: 300k lookups 1.07 -> 0.31 s), `many` as one INSERT;
  stage 14 NEON kernels (neon.c) checked on a model (tools/arm64.sh).
- 2026-12-21 09:20 UTC: stage 14 memory: MINIDB_MEMORY limit (bigmem.c,
  rowmem.c): rows and cache arrays beyond it live in an unlinked, mapped
  temporary file. 5.5 GB file: open + lookup 3 ms / 16 MB, full scan with
  MINIDB_MEMORY=64 63 MB of own memory. length() 8x faster on ASCII.

## Reflection 32 (moved 2026-12-21 23:25 UTC)
2026-12-21 22:15 UTC, reflection 32 (keyword index in the file, one-word
ranking, hybrid search in a fresh process, first embed()).
- Deep checks: full checking run 6388/6388, fuzzer 600 s (10613 runs, 0
  problems), unit tests, arm64 1820/1820, probe_cold/probe_fts_change on
  small-limit builds, 300 damaged keyword-index files: all clean.
- Gains: timelines with clock_gettime in a copy of the code (first embed:
  faults and a 3-thread race for 2 cores, not compute); per-phase rdtsc
  counters; counting rows per phase (an r95 query reads 3367 rows, the
  same lists as the exact one). tools/spec_ratios.py, new: SPEC's
  relative speed rules from perf/results.csv.
- Waste: a test harness that wrote 50 statements of 8 KB answers without
  reading (pipe deadlock, 10 min); measuring while the fuzzer ran; two
  int8 variants of the r95 walk that the row counts would have ruled out.
- Failing: spec_ratios.py says stage 11's ratios fail (r95 1.3x exact
  where 10x is asked; f01 slower than none because the bench's single pass
  pays first-use costs: column copies 35-55 ms, list copies 0.5-3 ms each)
  and stage 12's prepared 2x (the bench's Python reader takes ~4 us per
  line, the engine 1.2 vs 0.8 us).
- Design: fits; first-use costs (copies built lazily) show in single-pass
  benchmarks and first queries: build them with the index or the load.
- Next: 1. exploration (07:30 UTC): r95 vs exact; 2. first-use costs of
  filtered vector search; 3. prepared requests faster in the engine; 4.
  keyword index from the stored one; 5. edge-case SQL against sqlite3.


## Done entries moved 2026-12-22 00:20 UTC
- 2026-12-21 19:20 UTC: embed method bert_amx8, default (amx8.c, bert8.c,
  amx_attention.c; bert_pool.c split off): 8-bit weights and inputs, large
  inputs cut off: embed_docs_minilm 5.8 -> 2.9 s, a statement with a new
  8-word text 1.04 -> 0.61 ms, first embed() 17 -> 11 ms. Tools:
  samples.py (profiles without perf), ab.py, probe_embed_same.py.

## Done entries moved 2026-12-22 00:45 UTC
- 2026-12-21 19:50 UTC: server: commits that wait are answered by the hub's
  thread (hub_commit.c, split off hub.c): 8 clients 2.5 -> 3.0x of one.
  tools/probe_server_full.py (disk full under a server).

## Done entries moved 2026-12-22 01:20 UTC
- 2026-12-21 20:30 UTC: keyword index in the file (fts_file.c, fts_cold.c):
  one process per MATCH in 200,000 documents 550 -> 8 ms, one INSERT per
  process 0.8 s -> 2 ms. tools/probe_fts_change.py --file.

## Reflection 33
2026-12-21 23:25 UTC, reflection 33 (first-use costs, filtered vector
search, keyword index from the file, column indexes through writes).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (11359 runs, 0
  problems);
  sweep of every differential probe with a new seed: substr() at the ends
  of 64 bits (fixed), real -> text (known), group_concat order (known).
- Gains: spec_ratios.py turned two SPEC rules from "fail" to "pass"
  (f01 at least as fast as none: column copies made with the load, filter
  answers kept); measuring the plain user pattern (INSERT then lookup on
  1M rows) found 5-8 ms scans after every write.
- Waste: a test whose setup used generate_series (not in SQLite or SPEC)
  and failed silently: always print a count after a setup.
- Recurring: costs that only show after a write or on first use; the
  caches assume a version changes on any write, which throws away
  indexes that are still right (appends, UPDATEs of other columns).
- Design: fits. Weak spots: positions shift on DELETE (every
  position-keyed cache is rebuilt), and clones (every server write) start
  without column indexes.
- Next: 1. exploration 07:30 UTC (r95 vs exact); 2. column indexes in
  clones (server); 3. DELETE without position shifts for caches; 4.
  real -> text as SQLite 3.53 (5% of random doubles differ).

## Done entries moved 2026-12-22 01:52 UTC
- 2026-12-21 21:05 UTC: one word (or prefix, NOT) ORDER BY rank LIMIT k is
  a SIMD pass over count bytes and row lengths (fts_topk.c
  fts_rank_one_word): keyword bench 0.035 -> 0.016 s.

## Done entries moved 2026-12-22 02:08 UTC
- 2026-12-21 21:25 UTC: hybrid search in a fresh process (ORs over LEFT
  JOINs name the rows; phrases from stored places) 160 -> 5 ms; first
  embed() of a process 18 -> 14 ms (bench open_embed).

## Done entries moved 2026-12-22 02:14 UTC
- 2026-12-21 22:20 UTC: number columns of a table with vectors copied with
  its bulk load: first filtered searches (bench f1, f01) 45-60 -> 10-16 ms.

## Reflection 34
2026-12-22 01:37 UTC, reflection 34 (caches through writes, hybrid).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (11524 runs, 0
  problems); probes after each change (index_tail, filter_scan with
  sqlite, vec_index, colagg, txn, cold, semi; TSan server 0 problems).
- Gains: measuring the plain pattern "write, then search" again: 1M
  vectors, DELETE then filtered search 23.8 -> 3.4 ms, INSERT then
  search 8.5 -> 1.1 ms; hybrid 1.7 -> 1.2 ms per query (ascending ids
  found by binary search). Full bench: r95_f10 and r95_f1 now 4x faster
  than exact, r99_f1 3.4x (pass), f01 faster than none (pass).
- Waste: UTC times written from memory (wrong twice: always `date -u`);
  a measuring script that sent all statements before reading answers
  hung again (read per statement); a lazy position map was slower.
- Recurring: a cache that keeps state across versions is wrong in the
  one transition its probe did not make (a rebuilt index kept its pending
  deletes): extend the probe with each new transition first.
- Design: fits; new invariant: only table_touch_grown keeps the append
  window (catalog.h), every other change must touch. The full benchmark
  history shows no slowdown (pk_lookup 0.15 -> 0.24 s was the machine:
  the 12-20 build measures the same today).
- Next: 1. exploration 07:30 UTC: r95 must be 10x exact (now 2x),
  r99 3x (now 1.3x); 2. DELETE itself (1.3 ms on 1M rows) and the memcmp
  passes after one (a journal of deleted positions); 3. INSERT ... SELECT
  memory; 4. real -> text.

## Done entries moved 2026-12-22 03:56 UTC
- 2026-12-21 23:55 UTC: clones share their table's column indexes
  (refcounted positions; a rebuild makes a new node when threads run):
  server lookup after an INSERT on 300k rows 2.1 ms -> 63 us. TSan clean.
- 2026-12-21 23:05 UTC: column indexes stay in use through appended rows
  (1M rows: lookup after an INSERT 4.6 ms -> 40 us). probe_index_tail.py.
- 2026-12-21 23:00 UTC: keyword index of a table read into memory made from
  the stored one; pair postings sorted at once: 0.45 -> 0.21 s (200k docs).
- 2026-12-21 22:40 UTC: column-copy filter answers kept per table version:
  vector search with a 0.1% filter 16 -> 7 ms (50 queries, 1M rows).
  substr() at the ends of 64 bits as SQLite (funcdiff).

## Reflection 35
2026-12-22 02:55 UTC, reflection 35 (SQL paths after the first row; writes).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (10815 runs, 1
  problem: nested replace() 25 s on its way to the size limit: fixed,
  0.25 s); differential probes after each change; 30 query shapes on
  300k rows against sqlite3 (minidb faster in 22).
- Gains: a probe made to reach the hash-set path (8+ values, second row)
  found x IN (SELECT y) comparing texts in BINARY whatever the collation
  (~150 of 2069 collatediff statements in the old build). Speed: IN
  (SELECT) as lookups 66 ms -> 36 us, correlated EXISTS 600 -> 47 ms,
  small inner tables looked up, LIKE 'abc%' 17 -> 12 ms, hybrid 1.5x.
- Waste: UTC times guessed twice more: now always T=$(date -u +%H:%M) in
  the command that writes; a measuring script deadlocked on a pipe.
- Recurring: fast paths that start after the first row or second want
  (IN sets, automatic indexes, column copies, gaps closed) are where the
  probes did not reach: each probe must be checked to cross the switch.
- Design: fits. Weak spots: window PARTITION BY sorts with the generic
  comparator (2x SQLite); after a DELETE every cache compares all Row
  pointers once; real -> text digits (SQLite 3.53 makes 18-19 digits with
  its own arithmetic: EXPERIMENTS Ideas).
- Next: 1. exploration 07:30 UTC: r95 10x exact (now 2x); 2. window
  sort keys; 3. real -> text; 4. hub sessions storing index data.

## Reflection 36
2026-12-22 03:56 UTC, reflection 36 (SQL breadth: rows, JSON, pragmas).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (12579 runs, 0
  problems; unittests/sql/row_values.sql is in its corpus); sql_regress
  103/103; differential probes after each change.
- Gains: row values (none before: 'row value misused' for every (a, b));
  a probe of x IN (VALUES / compound) found the old build differing from
  sqlite in 1715 of 3600 queries (affinities of VALUES and compound
  columns are their last row's / core's, and SQLite converts both sides),
  now 1. json_patch/json_pretty, json_tree top row, table_info; window
  integer keys 22 -> 10 ms.
- Waste: little; a commit message gave the VALUES numbers wrongly (here
  correct). Python sqlite3 executes one statement per call (scripts).
- Recurring: SQLite's 'affinity of a subquery column' rules (scalar,
  compound, VALUES, IN) keep surfacing: Select.res now keeps every result
  expression of the last run, so new paths should use it.
- Design: fits. Row comparisons are evaluated per row (no index range for
  (a, b) > (x, y) yet: keyset pages scan); compound UNION dedup ignores
  column collations (Next 4).
- Next: 1. exploration 07:30 UTC: r95 10x exact (now 2x); 2. keyset pages
  through an index on the first column; 3. compound collations; 4. window
  text keys; 5. real -> text.

## Done entries moved 2026-12-22 06:15 UTC
- 2026-12-22 02:57 UTC: windows on 1-2 integer keys sort fixed records
  (22 -> 10 ms); substr() of ASCII texts by byte offsets (20 -> 17 ms).
- 2026-12-22 02:14 UTC: EXISTS correlated through one equality: the inner
  values of rows passing the rest of WHERE become a hash set once (1M
  rows 600 -> 47 ms; SQLite 50 ms). tools/probe_exists.py.
- 2026-12-22 02:08 UTC: stage13 fix: x IN (SELECT y) uses x = y's
  collation (y's explicit or column one too) also in its hash set (it
  compared texts in BINARY from the second row on); COLLATE keeps its
  operand's affinity. probe_in_set.py: NOCASE/RTRIM columns, COLLATE.
- 2026-12-22 01:50 UTC: `col IN (SELECT ...)` on an indexed column or the
  rowid becomes lookups (subquery run once unless correlated): 1M rows
  66 ms -> 36 us; probe_in_set.py --index.
- 2026-12-22 01:20 UTC: hybrid search: the LEFT JOIN semi-join list finds
  few keys in a column of ascending integers by binary search (checked
  once per version): hybrid bench 0.043-0.062 -> 0.034-0.036 s.
- 2026-12-22 00:45 UTC: caches after writes: appends keep the column
  copies, int8 copies and ivf entries without a pass over the other rows
  (table_grown_since); column copies close DELETE gaps. 200k x 384: INSERT
  then search 0.57 -> 0.37 ms (filtered 1.43 -> 0.58), DELETE then
  filtered search 2.86 -> 0.96 ms (2 cores, Xeon 2.1 GHz).
- 2026-12-22 00:20 UTC: column indexes kept through DELETE (rows noted as
  pending, taken out at the next lookup): 1M rows, lookup after a DELETE
  14.8 -> 3.1 ms. probe_index_tail.py now also deletes ranges and matches.

## Reflection 37
2026-12-22 05:05 UTC, reflection 37 (SQLite features found missing).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (10692 runs, 0
  problems); sql_regress and new probes (rowvalue, xindex,
  filter, compound --coll) after each change, also the checking build.
- Gains: trying a list of everyday SQLite statements found gaps no probe
  could (probes only vary what minidb parses): last_insert_rowid(),
  changes(), FILTER, indexes on expressions / partial (unique ones
  enforced, keys kept: INSERT 43 -> 0.03 ms), index pragmas, MATERIALIZED
  / INDEXED BY / ANALYZE / VACUUM; keyset pages through an index 9.9 ->
  0.3 ms; compounds with collations.
- Waste: one commit carried a use-after-free that the checking build had
  just reported (the command went on to commit): tools/gate.sh now stops
  before the commit.
- Still missing (Next 4; UPDATE … FROM, RIGHT/FULL joins, STRICT done since): triggers, WITHOUT
  ROWID tables, FILTER on
  json_group_*, DESC of plain index columns.
- Design: fits; new index kinds as their own list (Table.xindexes) kept
  the other paths untouched.
- Next: 1. exploration 07:30 UTC (r95 10x exact); 2. WITHOUT ROWID;
  3. triggers; 4. correlated subquery runs
  (1.2 us each vs SQLite's 0.13).

## Done entries moved 2026-12-22 06:40 UTC
- 2026-12-22 03:22 UTC: json_patch(), json_pretty(); json_tree's top row
  key and path as SQLite derives them from the path text.
- 2026-12-22 03:14 UTC: PRAGMA table_info / pragma_table_info().

## Done entries moved 2026-12-22 08:12 UTC
- 2026-12-22 03:43 UTC: row values as SQLite ((a, b) and multi-column
  subqueries in comparisons, BETWEEN, CASE, IN, UPDATE/DO UPDATE SET
  (a, b) = ...); x IN (VALUES / compound) with SQLite's affinities (old
  build: 1715 of 3600 probe queries differed, now 1). probe_rowvalue.py.

## Done entries moved 2026-12-22 09:05 UTC
- 2026-12-22 04:10 UTC: compounds compare with column collations; row
  value (a, b) > (x, y) adds a >= x for indexes (keyset 9.9 -> 0.3 ms).

## Done entries moved 2026-12-22 18:24 UTC
- 2026-12-22 11:45 UTC: a view over a compound gets SQLite's column types
  (first core's affinity, BLOB when another core can give text to a
  numeric column or numbers to a text one; declared type or INT/REAL/
  TEXT/NUM/BLOB). unittests/sql/view_compound_types.sql (13 of 14 equal
  to SQLite; a column through a FROM subquery still loses its declared
  type).
- 2026-12-22 11:35 UTC: exploration ended. Measured and dropped: ivf_pq,
  one search on two cores, pipelined row fetch, a second pivot per list,
  batched list ordering; embed(): short attention in f32, weight prefetch,
  tensor-parallel short texts, VNNI for few rows (EXPERIMENTS.md).
- 2026-12-22 10:30 UTC: exact vector search orders only the ~45 lists
  within its first bound of the k-th distance (ordering 137-169k -> 33-44k
  cycles a query at 1M, answers identical). Dropped: ivf_pq (PQ fast-scan,
  1.6x slower than ivf_rank), one search on two cores (wake-ups eat it).
- 2026-12-22 09:03 UTC: exact vector search: filters tested on the column
  copies before int8 bounds (vec1m_exact_f10 0.037 -> 0.019 s, f1 0.037
  -> 0.014); the centroid pass in 8 bits with rigorous bounds (139k ->
  71k cycles). Not merged (no gain): batched refine, exact walk reorder.
- 2026-12-22 08:10 UTC: ivf_rank is the default vector_index method
  (vec1m_r95 0.017 -> 0.012 s, r99 0.019 -> 0.014; build +30-85 ms); the
  1-bit scan 8 rows at a time (34 -> 25 cycles a row). Dropped: groups for
  the centroid pass (hybrid 5x slower).
- 2026-12-22 07:34 UTC: exploration vector_index: method ivf_rank (codes'
  bounds trusted to a calibrated scale below recall 1, rows ranked, exact
  distances for the best first): vec1m_r95 0.019 -> 0.014 s, build +0.27
  s; kept, not default. tools/vq.py, MINIDB_VTIME.
- 2026-12-22 06:34 UTC: PRAGMA table_xinfo (VIRTUAL/STORED kept in the
  file); listing pragmas read the file first (no rows as a first
  statement before); FILTER and DISTINCT on json_group_*; sum(count(*))
  is SQLite's prepare error; DESC kept on plain index columns.
- 2026-12-22 06:00 UTC: speed: the query's bit planes (3/6-bit codes)
  gathered 8 dimensions per multiply: planes 19.8k -> 9.7k instructions,
  r95 query (20k x 384) 47.0 -> 43.2 us CPU, same answers.
- 2026-12-22 05:51 UTC: schema names main.t / temp.t (also main.t.col,
  CREATE TABLE temp.t; errors as SQLite). unittests/sql/schema_prefix.sql.
- 2026-12-22 05:36 UTC: CREATE TEMP TABLE (not in the server yet);
  AUTOINCREMENT; STRICT tables; RIGHT / FULL JOIN as the last join.

## Done (older)
- 2026-12-22 05:14 UTC: UPDATE ... FROM (last join row wins; 80 -> 40 ms);
  correlated subqueries keyed on a rowid look it up (2226 -> 25 ms).
- 2026-12-22 04:52 UTC: aggregate FILTER; last_insert_rowid(), changes(),
  total_changes(); MATERIALIZED, INDEXED BY, ANALYZE / VACUUM accepted.
- 2026-12-22 04:41 UTC: indexes on expressions and partial indexes (unique
  ones enforced, keys kept: INSERT 43 -> 0.03 ms); PRAGMA index_list etc.
- Older entries: docs/history.md ("Done entries moved ...").

## Reflections

2026-12-22 11:25 UTC, reflection 39 (end of the vector_index exploration).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (11045 runs, 0
  problems); gate after every merge; answers compared on 1M exact and
  filtered queries for every exact-path change.
- Gains: ivf_rank default (r95 -30%), filters on column copies in the
  exact walk (f10/f1 -50%), 8-bit centroids, only ~45 of 2000 lists
  ordered by an exact search (1M exact 0.025 -> 0.019 s).
- Waste: ivf_pq took an hour to show its estimate needs twice the bytes;
  two cores per search, pipelined row fetch and a second pivot each
  died on a fact a 5-minute measurement shows (wake-up cost, the int8
  bound pass dominating, distance concentration): measure the premise
  first. Notes carried clock times guessed ahead of `date -u`.
- Recurring: wall-clock A/B between processes is noise (+-25%); only
  in-process alternation (rdtsc per variant) decides 5-10% changes.
- Design: vector search now reads the query's whole data cluster (big
  lists, 1500-2800 rows; nearest rows spread through it) with no rigorous
  bound left to split it; the approximate side is near its 1/3-bit
  limits. The short-text embed() (0.55 ms, 4x a vector search) is 2x off
  its weight-bandwidth bound: that is where search by meaning has most
  to gain.
- Next: 1. build session from 15:05 UTC (Next 4: triggers, WITHOUT
  ROWID, RIGHT/FULL not last, TEMP in the server); 2. next exploration:
  embed() of short texts split as tensor-parallel inference (heads per
  thread, partial sums), EXPERIMENTS "embed: where a short query's time
  goes"; 3. 4-bit list means for the r95 centroid pass.

2026-12-22 06:08 UTC, reflection 38 (SQL breadth, end of the build day).
- Deep checks: full checking run 6388/6388; fuzzer 600 s (10076 runs, 0
  problems; a first try died when the checking build was made while it
  ran: never build `check` during a fuzz run); gate after every commit.
- Gains: features SQLite users reach for daily (UPDATE ... FROM,
  RIGHT/FULL JOIN, STRICT, AUTOINCREMENT, TEMP, schema names), each
  compared statement by statement with sqlite3; correlated rowid lookups
  2226 -> 25 ms; the query bit planes halved (r95 -8% CPU).
- Waste: a probe script committed without its import (the gate does not
  run tools/); one fuzz run lost (above); timing A/B by wall clock with a
  fuzzer on the other core (use callgrind instruction counts, then CPU).
- Recurring: features meeting the server's shared catalog (TEMP) and
  the access paths that bypass open_source (keyed.c) need their own
  checks; a new FROM property must be checked in keyed.c too.
- Design: fits. The per-query vector path still spends ~half outside the
  lists (centroids, planes, statement): the exploration should measure
  that split first.
- Next: 1. exploration 07:30 UTC (r95 10x exact); 2. WITHOUT ROWID;
  3. triggers; 4. correlated subquery bound state; 5. TEMP in the server.

## Done entries moved 2026-12-22 22:50 UTC
- 18:08 UTC speed: single-row changes cost no pass over the table any more
  (1M rows: UPDATE by id 16 -> 0.03 ms, OR REPLACE 80 -> 0.1, upsert 17 ->
  0.02; on a file 14-85 -> 0.1 ms): keyidx.c. tools/probe_keyidx.py.
- 16:52 UTC ON CONFLICT actions of constraints are applied (were ignored);
  upserts test NOT NULL / CHECK first; OR FAIL in upserts and changes().
- 16:41 UTC snippet(), INSERT INTO t(t) commands of fts5, NEAR groups that
  do not match count nothing (SQLite 3.55); tools/fts_textdiff.py.
- 16:23 UTC tools/probe_nested.py (random queries of everything): ON reads
  outer queries; collations and affinities through subqueries and views.
- 16:12 UTC views: view.column, renames rewritten in their text; a
  statement whose RETURNING fails changes nothing.
- 16:01 UTC speed: softmax of the tile attention without a maximum pass
  (400 texts of 100 words 0.597 -> 0.570 s).
- 15:55 UTC wrong answers in correlated subqueries through FROM / WITH,
  duplicate names, brackets, RIGHT/FULL JOIN anywhere, IS TRUE, 1_000.
- 15:33 UTC embed method bert_int8: the 8-bit text model without AMX
  (VNNI, AVX2, NEON): 400 long texts 11.4 s (f32) -> 1.4-3.4 s.

## Done entries moved 2026-12-23 01:35 UTC
- 21:46 UTC speed: range 0.048 -> 0.029 s: ordcopy.c (running sums in
  index order), answers of quick statements handed over together
  (output.h out_next), realtext.c (doubles to text, exact, 60 ns).
- 21:05 UTC speed: join3 0.028-0.039 -> 0.010 s: joinplan.c, hashjoin.c,
  the outermost table read as a one-table scan. tools/probe_join_plans.py.
- 20:11 UTC wrong answer (older): BETWEEN on another table's column with a
  table without INTEGER PRIMARY KEY outermost.
- 20:04 UTC speed: area commits (grouped): waiting single changes share a
  sync, single_inserts 0.96 -> 0.041 s. tools/probe_commit_groups.py.
- 19:25 UTC server: two readers that need an automatic index at once no
  longer crash. tools/probe_server_reads.py.
- 19:17 UTC speed: first groups, DISTINCT and running totals with LIMIT
  from the start of an index. tools/probe_first_groups.py.
- 19:08 UTC speed (three commits): pages and ends of tables, texts and
  NULLs in WHERE on column copies, lookups. tools/everyday.py (84
  statements against sqlite3 on 1M rows).

## Reflection 40
2026-12-22 18:24 UTC, reflection 40 (build session after 9 commits).
- Deep checks: full checking run 6388/6388; fuzzer 3 x 10-15 min (35,736
  runs, 0 problems), now also mutating whole scripts so that statements
  find their tables.
- Gains: probes that build whole random programs (probe_nested,
  probe_conflict, probe_keyidx) found more wrong answers in an hour than
  a day of single features. Timing one-row statements on 1M rows showed
  a 1000x gap to SQLite that no benchmark has.
- Waste: a commit before the gate had finished (chain them); two bugs of
  my own that only the larger probe tables and small_limits.sh showed.
- Recurring: checks that fail quietly: small_limits.sh hid a crash behind
  a pipe (now pipefail); documented "known differences" that were gone.
- Design: fits. Table.rows as one array is the last thing that grows with
  the table on a change (0.4 ms at 1M rows).
- Next: 1. review exp/statements-parallel when it is ready; 2. fsync and
  commit path of single inserts (0.1 ms each) and server_commit_8, below
  its 3x target in some runs; 3. WITHOUT ROWID; 4. time other everyday
  statements on 1M rows (OFFSET pages, DISTINCT, IN lists, LIKE).

## Done entries moved 2026-12-23 02:12 UTC
- 22:43 UTC reviewed exp/statements-parallel (area statements: waiting
  SELECTs on all cores): new default; statements that wait for a column
  copy help to make it (threads_shared).
- 22:09 UTC wrong answer of 21:05 fixed: t LEFT JOIN o WHERE o.id > 5
  kept rows without a match (carried-over conditions, joinplan.c).

## Done entries moved 2026-12-23 03:31 UTC
- 01:00 UTC (23 Dec) speed: joins that only count their last table take an
  index lookup's rows at once (joincount.c): 147 -> 13 ms.
- 00:52 UTC (23 Dec) speed: correlated subqueries run once per different
  outer values (memo.c): 1M rows 720 -> 99 ms, 3.0 -> 0.14 s; joins in
  them no longer run out of memory unless every key differs.
- 00:30 UTC (23 Dec) speed: `WHERE distance < c` in vector searches: nearest
  5 under a threshold 4.4 -> 0.26 ms, count under it 3.1 -> 0.63 ms.
- 00:26 UTC (23 Dec) views, WITH tables and FROM subqueries are folded into
  their query (fold.c): a lookup in a view of 1M rows 160 -> 0.01 ms, a
  vector search over a subquery 6.4 -> 0.4 ms. Subqueries have no rowid.
- 00:09 UTC (23 Dec) speed: ORDER BY an indexed column with LIMIT over a
  join walks the index (1M rows: 220 -> 0.1 ms). tools/probe_join_topk.py.
- 00:05 UTC (23 Dec) joins loop as SQLite plans them (joincost.c), tables
  without an index in its automatic index's order: rows, ties and
  group_concat as from SQLite; LEFT + INNER joins 3-10x faster.

## Reflection 41
2026-12-23 01:34 UTC, reflection 41 (same run, 18 commits since the last).
- Deep checks at dccfc64: full checking run 6388/6388, small_limits,
  threads and arm64 ok, thread sanitizer 0 reports, fuzzer 4 runs of 10-12
  min (about 35,000 scripts, 0 problems).
- Gains: modelling SQLite's planner (joincost.c) instead of tuning a score
  made the order of rows equal in 99-100% of the probe's queries, and the
  plans it picks are the faster ones, too. Folding subqueries (fold.c) and
  keeping correlated results (memo.c) were 10-1000x on statements people
  write every day, on 1M rows; no benchmark has them.
  The largest gap was in search itself: a distance or a rank ordered
  over a join (how searches are usually written) scored every row; found
  by writing down queries of an application, not of a benchmark.
- Waste: three wrong answers of my own (a carried-over condition, an ON
  tested after a LEFT JOIN's row of NULLs, unknown names in subqueries
  that never run); each found by the next larger probe, none by the 6388
  tests. Conditions that hold for NULLs (IS, IS NULL, OR) were missing in
  the join probes and are in them now.
- Recurring: subqueries bind late, so everything that has to know what a
  query reads (indexes that cover it, ONs, memo, aggregates of an
  enclosing query) must call bind_unrun first.
- Design: fits. Next to grow: memory of correlated subqueries (Ideas).
- Next: 1. release a subquery's memory after each run; 2. first groups
  with running windows (GROUP BY day … OVER (ORDER BY day) LIMIT 10: 62
  against 5 ms); 3. EXCEPT / INTERSECT by hash without sorting (128
  against 39 ms); 4. `x IS y` as a lookup in joins; 5. WITHOUT ROWID.

## Reflection 42
2026-12-23 07:22 UTC, reflection 42 (same run, 30 commits since the last).
- Deep checks: full checking run 6388/6388, small_limits, threads, arm64
  ok; fuzzer 5 runs of 7-15 min: one use after free (an index built again
  while the statement read it; fixed), then 0 problems in 19,000 scripts;
  thread sanitizer: one race (rows of the int8 copy let go on several
  threads; fixed).
- Gains: writing down queries of applications kept finding searches that
  scored every row (joins, scores, missing vectors, query vectors from
  elsewhere, near-duplicates: all 10-100x now). Then a chance find (a join
  tested `a.id % 500 = 3` on finished pairs: 100 s) led to
  tools/probe_slow.py: random queries by how many times slower than
  sqlite3 they are. It found ten more gaps of 10-2500x within an hour,
  none of them in a benchmark. Should have been written weeks ago.
- Waste: measuring on a noisy machine (alternate runs, medians); docs
  edited with times I had guessed.
- Recurring: a flag that says "this holds" set before every current row
  was tested (Scan.by_early); planning costs that small queries notice
  (join3 2 -> 6 ms, seen only in the benchmark): run it before committing.
- Design: copying SQLite's plan everywhere costs speed where the order of
  rows cannot show; joinown.c now decides by real sizes there. More of
  that is the best next step.
- Next: 1. own order also where a full ORDER BY hides the rows' order;
  2. EXCEPT / INTERSECT with ORDER BY and LIMIT from both sides' first
  rows; 3. first groups under HAVING and running windows; 4. memory of
  correlated subqueries; 5. conditions into UNION ALL views.

## Reflection 43
2026-12-23 10:57 UTC, reflection 43 (same run, 9 commits since the last).
- Deep checks at ee60b3e: full checking run 6388/6388, fuzzer 15 min
  (14,144 scripts, 0 problems), small_limits ok, all probes: only known
  quirks and what SQLite 3.55 changed. arm64 and threads last at 05-07 UTC.
- Gains: random statements that CHANGE data, compared with sqlite3
  (probe_self_change, probe_upsert, probe_alter, probe_index_tail): more
  than ten bugs in a few hours, some of them wrong data that was stored,
  while all 6388 tests passed. Until now nearly all probes only read.
  Speed: indexes that follow changes (100x on change + lookup), bulk
  upserts (7x), recursion (10x), unique keys in slot tables (3x).
- Waste: ~40 min following SQLite 3.55 (the container's Python was
  updated) before checking which version the tests are from. Ask both
  Pythons and tests/ first (docs/DEVELOPMENT.md "Which SQLite").
- Recurring: a pointer to an old row kept over a change of that row (3 of
  the bugs): take the copy, or swap the pointer, before the row is freed.
  Work per row over arrays of the whole table (flags, keys, positions).
- Design: fits. What is written as "expression = value" is the last common
  lookup without an index (lower(email), json_extract(...)).
- Next: 1. indexes on expressions and partial indexes as access paths;
  2. closing the gap in Table.rows; 3. EXCEPT / INTERSECT with ORDER BY
  and LIMIT; 4. first groups under HAVING; 5. memory of correlated
  subqueries.

## Done entries moved 2026-12-23 19:42 UTC
- 14:18 UTC (23 Dec) speed: a table read whole from the file takes its column
  indexes from there, too (colidx_load.c), and all of them are stored, with
  the prefixes of two columns ("CIX2"; older files are read): queries in a
  process of their own that need two whole tables of 200-300k rows and an
  index 150-515 -> 50-97 ms.
- 14:02 UTC (23 Dec) speed: `x IN (SELECT col FROM t)` and EXISTS look values up in
  t's index while they are few beside its rows (a set of all of them only
  after that; EXISTS with more conditions runs per row for as long as that
  costs less): 100 rows against 300k 25-45 -> 0.2-0.4 ms.
- 13:36 UTC (23 Dec) speed: an OR whose sides all have an index (ixor.c), lists
  of row values, x = 1 OR x = 2, LIKE 'abc%' over a NOCASE index and GLOB
  'abc*' read only those rows: 200k rows 8-23 -> 0.02-0.1 ms.
- 14:40 UTC (23 Dec) speed: indexes on expressions, NOCASE / RTRIM and partial
  ones are stored in the file as well, and what reads a large table in part
  uses the first two items of every index (cold_index.c): one statement per
  process on 300k rows by a partial index 22.5 -> 2.0 ms. Fix, wrong data
  stored: a new process did not check unique indexes on expressions or
  partial ones when it wrote to a large table it had not read
  (probe_cold_write.py and probe_index_alter.py find it now).

## Done entries moved 2026-12-24 00:30 UTC
- 15:48 UTC (23 Dec) speed: a correlated subquery on a large table still in the
  file reads its few rows anew for each run and lets them go (cold_release),
  instead of reading the table at its 65th run: a count, the last or no
  comment per task 40 -> 3-4 ms in a process of its own. Fixes: FILTER made
  aggregates of a NOCASE column compare its texts as BINARY (count(DISTINCT),
  max, group_concat(DISTINCT)); tools/probe_cold.py compared half its queries
  with a run that had not read the tables either.
- 15:11 UTC (23 Dec) speed: in a large table still in the file, the ends of an
  index's run are found by reading a few rows where its 8-byte prefixes are
  alike (cold_edge.c), and ORDER BY … LIMIT, min() and max() along an index
  read their rows only: 300k rows, one statement per process: a web address
  21.9 -> 2.0 ms, a day of a year's times 32.5 -> 2.7, the last three
  42.9 -> 1.8. tools/probe_cold_ends.py (12,100 processes 0 differ).

## Reflection 45
2026-12-24 00:20 UTC, reflection 45 (same run, 13 commits since the last).
- Deep checks at 23:55 UTC: full checking run 6388/6388, fuzzer 15 min
  (11,035 scripts, 0 problems), small_limits, threads, arm64, all 30 methods,
  the full run on builds that see no AVX2, no AVX-512, no AMX: ok.
- Gains: speed first (transactions, single changes, queries in a process of
  their own: 10-100x), then 9 wrong answers or crashes found in 4 hours by
  running old probes in new ways: stand-ins for the program (a process per
  query, literals as parameters, a server), damage aimed at the pages'
  fields, other compile settings, macOS's types.
- Lesson: three of the nine were this run's own (23 Dec 17:42-20:32), each in
  a new short cut for tables still in the file, each past a green gate. A new
  short cut needs the stand-ins at once, not a probe of its own only (which
  asks what its author thought of).
- Waste: chasing the order of ties; SQL leaves it open and SQLite's own
  versions differ.
- Next: 1. compounds and joins with ORDER BY … LIMIT that read everything
  (probe_slow: INTERSECT 2 ms against 0.02); 2. the text model with FP16
  (Ideas, for the explorer); 3. groups of a join of large cold tables.

## Reflection 44
2026-12-23 16:57 UTC, reflection 44 (same run, 13 commits since the last).
- Deep checks: full checking run 6388/6388, fuzzer 15 min (11,133 scripts,
  0 problems), threads, arm64 and small_limits (now with six more probes) ok.
- Gains: timing everyday queries of an application (112 of them on a
  multi-tenant schema, 1.3M rows) against sqlite3, warm and one per
  process: gaps of 10-1000x that no benchmark or test showed (indexes by
  several columns, NOCASE, expressions, partial ones, OR, joins by two
  columns, long texts in stored indexes, sorts). Now 1.0 s against 1.8 for
  all of them when warm; one per process about 1.5 against 0.95 (80 of
  them; whole tables are read).
- Found on the way: unique indexes on expressions were not checked in a new
  process (duplicates stored), FILTER lost collations, a probe whose two
  sides did the same thing. Probes that run a process per statement find
  what those with one long session cannot.
- Waste: optimizing by guess what a sample could tell (grouping before a
  join made selective queries 20x slower until it asked for the share).
- Recurring: a shortcut for one caller, written again for the next (range
  walks, sorts): keysort.c, ix_picks and cold_entries replaced 3-5 each.
- Next: 1. subqueries per row as one grouped pass (counts per parent);
  2. joins and GROUP BY one per process without reading whole tables;
  3. groups along an index; 4. closing the gap in Table.rows (DELETE).

## Done entries moved 2026-12-24 00:55 UTC
- 17:42 UTC (23 Dec) speed: joins on tables in the file use conditions on each
  table and the few rows they leave of the small ones (cold_join.c): one per
  process 50-87 -> 3-17 ms; `LIKE '%text%'` over 200k rows 14-17 -> 3-6 ms
  (scan_cc.c). PRAGMA integrity_check finds NULLs in NOT NULL columns and
  equal entries of unique indexes, too (integrity.c). UPDATE OR IGNORE and
  RETURNING take the rows in the index's order also at its first use.
- 17:12 UTC (23 Dec) speed: a correlated subquery that aggregates the rows of one
  key is computed for all keys at once when its runs have cost as much
  (subgroups.c): a count per task, 200k tasks, 374 -> 141 ms. Fix: since
  16:53 a process that read a changed table with its stored index could
  crash (colidx_load.c, no sort key). The gate runs short probes with new
  random numbers now (tools/gate_probes.sh), which find such things.
- 16:48 UTC (23 Dec) speed: a radix sort by lists of values (keysort.c) for column
  indexes, ORDER BY, GROUP BY and windows; an aggregate's state is 64 bytes
  (was 152); a large LIMIT cuts a buffer down instead of keeping a heap:
  indexes on 600k rows 86-442 -> 32-130 ms, ORDER BY of 300k rows with a
  LIMIT 265-633 -> 27-113, 200k groups 118 -> 45, a window's sort 460 -> 176.
- 16:19 UTC (23 Dec) speed: joins with GROUP BY group the large table's rows
  before they join them (joingroups.c; group.c's loop is groupscan.c now):
  400k rows with 20k, a count per key 70 -> 18 ms (sqlite3 188), a sum per
  column of the joined table 61 -> 10. A joined table's columns count as one
  value per group when its key is equal to a GROUP BY term, so more joins
  take the order of their sizes. tools/probe_join_groups.py (22,000
  queries 0 differ).

## Done entries moved 2026-12-24 12:10 UTC

- 20:04 UTC (29 Dec) speed: the newest rows, `ORDER BY placed_at DESC LIMIT 20` where no index has that order (150,000 orders, 20,000 users, 400,000 items; in memory / a fresh process, ms; SQLite 5-7, with a subquery, a join or groups up to 210). The best of the last rows are a bound for all others: a table 6.5 / 20 -> 0.4 / 5.6; pages far on (OFFSET 1000) 30 / 44 -> 1 / 8; with subqueries in the result 6.5 / 141-215 -> 0.5 / 6; joined with users 17 / 22-45 -> 0.6 / 5.5, with a condition on them 3-42 / 21 -> 1.5 / 7; grouped by the rows (`count(i.line) … GROUP BY o.id`) 5-17 / 150 -> 0.7-1.4 / 6. New `laterows.c`: the first rows' ids by a pass over their table alone, then the join, the groups or the subqueries for these; joins in memory begin with the first rows before they are planned, if the other tables' conditions leave enough of them. A pass over the file that reads few columns counts half before a table is read whole: statements that look at a table twice 21-23 -> 12 ms. New `tools/probe_newest.py` (gate). Gate ok.
- 18:59 UTC (29 Dec) speed: documents like another one, `SELECT b.doc_id, min(vec_distance_cosine(a.v, b.v)) … FROM chunks a JOIN chunks b ON b.doc_id <> a.doc_id WHERE a.doc_id = 5 GROUP BY b.doc_id ORDER BY 2 LIMIT 10`: each of the few vectors is searched for once and exactly, and the rows found are all that can count, in memory as from the file before (200,000 x 256, 8 chunks: 35 -> 19 ms, ten documents in a row the same). Rows within a distance are looked for in the 4-bit copy first where the lists do not leave few (2.2 -> 1.1 ms), and by the lists also beside other conditions. USAGE has the search forms that need no rewriting. Gate ok.
- 17:36 UTC (29 Dec) speed (since 15:22): searches whose tables are still in the file (a fresh process per query; 200,000 x 256, ms). First rows per group: `row_number() OVER (PARTITION BY d.lang ORDER BY distance)` with ORDER BY the group and LIMIT 210-270 -> 9-12 (in memory 41 -> 9), by a column of the large table 134 -> 16 (33 -> 9), the same for `min(distance) … GROUP BY`, also with conditions that hold subqueries (93-118 -> 15-33) and with OFFSET (300 -> 67). Mixed scores over a LEFT JOIN: a row without a partner makes a score NULL only where the expression says so, and whether there is one is asked (150-200 -> 11-26); CASE and coalesce() over such columns no longer count as NULL. DISTINCT, ORDER BY and plain passes take what an index has (40-60 -> 7-20), also when subqueries read the row (anti-joins 83 -> 13), and so do many rows looked up by rowids. A frequent word's hits: joined only with the rows the other conditions leave, all ranks at once after some thousand were asked for one by one, rowids with gaps found from their likely place (110-140 -> 35-60); a mix of rank and distance looks for the rows within its bound first. Exact searches sort only the first candidates (112 -> 81), and a joined search's second round takes as many rows as the first one says. Probes: `probe_mix_scores.py` (LEFT JOIN with and without gaps), `probe_cold_cover.py` (DISTINCT, subqueries, many rowids). Gate ok.
- 15:22 UTC (29 Dec) fix (since 11:39): on a table still in the file, without an index for it, `ORDER BY distance NULLS LAST LIMIT k` gave fewer rows than there are when fewer than k have a distance (a query vector of zeros: none). Speed, 200,000 x 256 (in memory / a fresh process, ms): groups whose key WHERE fixes, `min(distance) … WHERE d.lang = 'en' GROUP BY d.lang` 38 / 410 -> 8 / 15, `row_number() OVER (PARTITION BY d.lang ORDER BY distance)` 103 / 310 -> 10 / 45; query vectors from a subquery are known to the ways for groups, too; documents by their best chunk's rank with other aggregates (`min(rank), count(*)`, title) 9 / 130 -> 2.5 / 15; joins in the file look rows up by the keys of the source with the fewest; groups of an indexed column of the large table 66-118 -> 15 in a fresh process. Exact searches through the stored codes are charged to the table, so that a session that asks many reads it into memory. `tools/probe_search_mix.py` with more groups by rank, `tools/probe_file_exact.py` with NULLS LAST and vectors of zeros. Gate ok.
- 14:10 UTC (29 Dec) speed: scores with a keyword search's rank in them, `… FROM chunks_fts f JOIN chunks c ON c.id = f.rowid WHERE f MATCH 'word' ORDER BY 0.7 * (1 - distance) - 0.3 * bm25(f) DESC LIMIT 10`: the best row's rank bounds the distance of the first ones (`mixcap.c`), when many rows are found: 200,000 x 384, a word in 168,000 / 65,000 texts: 23 / 10 -> 1.4 / 1.6 ms, a fresh process 330 / 140 -> 60 / 110 (200,000 x 256: 180 -> 32). Where the other terms tell more than the distance (`+ 0.5 * boost`) each row's score is bounded by the vectors' 8-bit copies first (new `colbounds.c`): 16-17 -> 8-9 ms. A keyword search's rows from the file whose values nobody asks for lie in one block: 168,000 hits counted 10-15 -> 4.2 ms, joined for the nearest ones 35 -> 18. `colexpr.c` split (`colexpr_run.c`); `tools/probe_mix_scores.py` with ranks, wide terms, 18,000 rows. Gate ok.
- 13:00 UTC (29 Dec) speed: the first searches of a process on a table without a vector index (or where it is no help: `ORDER BY 1 - distance LIMIT 1000`, wide ranges) take all distances from the file on all cores and keep the nearest few thousand rows (new `filenear.c`), instead of row by row or after reading the table into memory: 200,000 x 256, 2 cores: `ORDER BY distance LIMIT 5` 65 -> 33 ms, scores, joins with documents and groups 140-240 -> 35, `WHERE distance < 0.8` 64 -> 34; two searches 195 -> 70, from the third on in memory as before. A selective filter is known from a look at 128 rows and goes the old way. `tools/probe_file_exact.py` drops the index in a third of its rounds; `tools/probe_triggers.py` leaves out scripts whose triggers double a table with every row (SQLite takes minutes, too). Gate ok (once failed on a rest known for long: an UPDATE whose subquery reads the changed table through a view that SQLite makes once).
- 11:39 UTC (29 Dec) fix and speed, searches of a process of its own. Fix: the mixed scores of 09:57 and the related documents of 28 Dec took the rows of an approximate search in the file for all nearest ones (their probes asked for recall 1): exact now, and the probes run at the default target. Speed: exact searches in the stored index go by what its 3-bit codes say for certain about each distance (new `ivf_sure.c`, `ivf_file_sure.c`; the angle between a code and what it stands for is stored, so a distance is known to ± 0.2 |e||w|, where a list's radius says ± |e||w|): 200,000 x 256 with overlapping clusters, `ORDER BY 1 - distance DESC LIMIT 5`, best documents, `row_number()` 180-220 -> 6-9 ms, `WHERE distance < 0.3` 65 -> 8, also with `ORDER BY pos LIMIT`, `BETWEEN` (in memory, too: 46 -> 1.7) and as a condition of IN and EXISTS; approximate searches read the second codes only of rows the first ones leave (6.7 -> 4). Fix (wrong answers, older): in a transaction that had changed a large table still in the file, `… WHERE id >= (SELECT max(id) FROM t)` read the table's old rows, once the subquery had read the table whole. New `tools/probe_file_exact.py` (gate). Gate ok.
- 09:57 UTC (29 Dec) speed: the first rows by a distance and other terms (`ORDER BY vec_distance_cosine(c.v, q) - d.created * 1e-10`, `… * CASE d.lang WHEN 'en' THEN 0.9 ELSE 1 END`, `0.8 * (1 - distance) + 0.2 * boost DESC`), which no index sorts by (new `mixcap.c`): the least and largest values of the other columns and the scores of the nearest rows, which a search finds, bound the distance of the first rows; only those within it get a score. 200,000 vectors of 256 numbers: 11-35 → 3-11 ms in memory, 54-92 → 5-32 in a fresh process (there the rows come from the search in the stored index, more of them until they are enough); 60,000 × 64: as before in memory, 8-17 → 2-12 in a fresh process. `tools/probe_mix_scores.py` (each query again with `+ 0 * random()`).
- 08:48 UTC (29 Dec) speed and memory of subqueries that run once per row: with a WITH table or a recursion of their own (`(WITH RECURSIVE up AS (…) SELECT group_concat(name, '/') FROM up)`, a path per row, failed with "needs more than 1536 MB" from 75,000 rows on) they are bound once now and take no memory per row: 400 → 86 ms for 20,000 paths, a WITH table with one reader 48 → 1.5 (it becomes that reader's subquery, `cteown.c`), recursions are filled again (`cte_again`), VALUES 52 → 14; the steps of any recursion that joins run as they are bound: 200,000 steps 528 → 110 ms. Keyword searches by a text of the outer row in a join (`(SELECT … FROM f JOIN docs d ON … WHERE f MATCH q.text ORDER BY rank LIMIT 1)`) 1.3 → 0.05 ms per row, no memory per row either; so do subqueries that look for rows without a partner. An INSERT … ON CONFLICT DO UPDATE whose subqueries read other tables than its own goes the way for many rows: 50,000 rows 202 → 26 ms, 245 → 27 MB. fix: use after return where EXISTS asks a recursion for its rows one by one; a fresh process said "no such column" for a LEFT JOIN … IS NULL over a large table with a subquery on an outer row in ON. New `tools/probe_with_again.py`; probe_memory.py and probe_fts_shapes.py know searches per row.
- 06:44 UTC (29 Dec) fix (wrong answers of a process that had not read the table yet, large tables): `GROUP BY … HAVING … LIMIT` along an index lost groups or gave none when the first round found too few (since 26 Dec: a second round went on where the first had stopped reading; now every second round starts anew, `cold_unfill`); a FULL JOIN with a condition on the left row lost the rows without a partner (`cold_join.c`); `ORDER BY round(bm25(f), 1), …` over a join ordered by NULL (`joinplan.c`). New `tools/cold_probes.sh` in the gate: forty probes, a process per query, tables of 40 rows counted as large (2.5 minutes); unittests/file/cold_answers.sql. Row order without ORDER BY: `day >= (SELECT max(day) FROM t) - 7` and other bounds with a subquery inside count as bounds of an index, `id IS NOT NULL` in an OR names no table (`jointerms.c`).
- 05:05 UTC (29 Dec) fix (since 25 Dec): a join in a fresh process with a condition on one table through a correlated subquery, `… WHERE (SELECT lang FROM docs d WHERE d.id = c.doc_id) = 'en'`, over more rows than an index finds gave no rows (`cold_join.c` moved the condition into a query of that table alone, where the subquery saw other columns). Found by the new `tools/probe_search_mix.py`: random statements of a search application, each in memory, in a process of its own and with distances that nothing recognises; in the gate (1,500 of them take 20 s), and `--worst 15` lists the slowest forms.
- 04:37 UTC (29 Dec) speed, searches of a process of its own (96,000 chunks × 64, 12,000 documents): keyword searches grouped by document, with subqueries, snippets or a mixed score 60-95 -> 10-30 ms (the fts5 table was read whole for columns nobody asked for); the nearest rows of each of a few groups (`GROUP BY d.lang`, `row_number() OVER (PARTITION BY d.lang …)`, new `groupcap.c`: the distance of the last one needed goes to WHERE) 30-80 -> 15-33, in memory 7 -> 2.5 and 27 -> 3.5; a table is read by all cores, without its vectors if a join leaves them alone, and its first few searches scan (26 -> 3 ms). Reports by partitions, first page (`sum(x) OVER (PARTITION BY cust ORDER BY day) … ORDER BY cust LIMIT 50`, 500,000 rows, new `firstparts.c`) 41-146 -> 0.7-13. `avg()` and `min()` of a distance per group with LIMIT 20 -> 3.6, related documents of a tenant 46 -> 1.6. fix (since 25 Dec): `SELECT doc, min(distance) … WHERE pos = 2 GROUP BY doc ORDER BY 2 NULLS LAST LIMIT 50` in a fresh process without a vector index saw the first rows of the table only; more probes of the gate now ask with a process per query. New `probe_first_pages.py`.
- 02:26 UTC (29 Dec) reflection 55 (below); full benchmarks alternately with 28 Dec: nothing slower; README and results.csv updated.
- 01:40 UTC (29 Dec) speed: from the file (a fresh process, 96,000 × 64), rows within a distance (`WHERE vec_distance_cosine(v, q) < 0.4`, as a score, in joins, `IN` and `EXISTS`) come through the stored index if its centroids say they are few (new `cold_near.c`): 12-14 -> 1.6-3.8 ms, wide ones as before; chunks near several chunks of a document (pairs, per document, `row_number()` per chunk) 44-147 -> 2.5-3.5; documents by a subquery's best distance 20-55 -> 2-11, also over two tables (155 -> 1.7 in memory). fix (always there): the columns of a row subquery have no collation in a comparison (`(SELECT z, w FROM s) = (t.d, t.b)`, as SQLite 3.55). `probe_vec_cold.py` asks for thresholds, too.
- 00:21 UTC (29 Dec) speed: the row that a search starts from (`FROM chunks a, chunks b WHERE a.id = 7 ORDER BY distance`, `WITH q AS (SELECT v, tenant … WHERE id = 7)`, LIMIT 1) leaves FROM like a row of totals (`onerow.c`): from the file 70 -> 0.8-3 ms, in memory 5.6 -> 0.7; subqueries that read no row become their values in comparisons and MATCH (`wherefix.c`): `d.tenant = (SELECT tenant …)` 119 -> 3 ms, `MATCH (SELECT words FROM q)` 57 -> 0.9, hybrid searches with a table of the question 48 -> 1-2 (from the file); filters test several conditions a block at a time, the sharpest first, also over REAL columns (500,000 rows: `amount > 20 AND day < 100` 4.3 -> 0.5 ms, `id <> 5 AND cust = 7` 3.9 -> 0.6). fix: a condition went through an equality under the NOCASE of a UNION ALL's first part to its other parts (rows were missing)
- 22:46 UTC (28 Dec) speed: an item of one row beside a large table, `WITH p AS (SELECT avg(a) AS m …) … FROM t, p WHERE t.a > p.m` or a total to divide by, is no join any more (new `onerow.c`: its columns become subqueries; 500,000 rows: 28-75 -> 1.2-12 ms, shares of a total over a join 53 -> 7.5); conditions that read no row, `EXISTS (SELECT 1 FROM members WHERE user = 7)`, are worked out before the rest is planned (groups 41 -> 5 ms); documents by `(SELECT distance … ORDER BY 1 LIMIT 1)` 21 -> 0.3 ms. tools/probe_one_row.py (0 of 6,000 differ), in the gate
- 21:56 UTC (28 Dec) fix (wrong answers since 26-28 Dec, found by tools/wrap_all.sh over every probe): JSON made of constants inside an expression whose values have copies was taken for a text (`WHERE json_object('k', CASE … json_array() END) = '{"k":[]}'` found no row of large tables, GROUP BY split a group); a NOCASE column behind two UNION ALLs compared as BINARY; a column of expressions behind a UNION ALL in another UNION took a type from the wrong arm. speed: a WITH table read at several places, each with `=` or IN on a key: a query of its own per place (new `cteown.c`; grouped or numbered 500,000 rows read twice: 130-147 -> 0.6-1.2 ms); layers of queries on a UNION ALL (42 -> 0.06 ms); documents ordered by a subquery's best distance (new `subbest.c`, 5.4 -> 0.3 ms); EXISTS drops DISTINCT and ORDER BY (9 -> 0.03 ms). `probe_stacked.py` reads WITH tables twice, in the gate
- 19:50 UTC (28 Dec) fix (since 19:05): `LEFT JOIN … WHERE o.id IS NULL` in a view, subquery or WITH table folded into its reader crashed where another condition found the few rows (`WITH z AS (…) SELECT … WHERE c = 5`). speed: semi- and anti-joins by texts, too (100,000 users, 200,000 events: `email NOT IN (SELECT email FROM ev)` 63 → 2.4 ms, `NOT EXISTS` 27-37 → 2.3, `LEFT JOIN … IS NULL` 36 → 2.3): new textset.c, the inner column's texts as a hash table kept with its copy. unittests/sql/partners.sql; tools/wrap_all.sh wraps the queries of probe_near_caps and probe_lead_joins with their distances.
- 19:05 UTC (28 Dec) speed: rows with or without a partner (100,000 customers, 500,000 orders): `NOT EXISTS (SELECT 1 FROM orders o WHERE o.cust = c.id)` 12 → 0.2 ms, with `AND o.state = 'open'` 11 → 2 (with an index on cust 54 → 2), `id NOT IN (SELECT cust FROM orders)` 19 → 0.13, `id IN` 20 → 0.2, `LEFT JOIN … ON … AND o.state = 'open' WHERE o.id IS NULL` 72 → 2 (in a fresh process 137 → 25), `(SELECT count(*) …) = 0` 35 → 0.13, `EXISTS (… LIMIT 1)` 35 → 0.17: the integers of the inner column as bits, kept with its copy, tested block by block (new colset.c; antijoin.c turns the LEFT JOIN into it). Aggregates of the partners per row (`(SELECT count(*) FROM orders o WHERE o.cust = c.id) AS n … ORDER BY n DESC LIMIT 10`, `> 5`, `avg` by region) 57-60 → 14 (in a fresh process 170 → 95): all keys at once where every row asks. Documents with a chunk within a distance (`EXISTS`) 9.5 → 0.6. fix (since 14:17): the first row of each partition by a number, joined with another table under a LIMIT, could be another one of equal rows in tables of up to 4,096 rows. New tools/probe_semijoins.py.
- 17:01 UTC (28 Dec) speed: documents by their best chunk with a threshold or other aggregates beside it (`SELECT doc_id, min(distance) AS best, count(*) … GROUP BY doc_id HAVING best < 0.5 ORDER BY best LIMIT 10`, 96,000 × 64): with HAVING 5.1 → 0.19 ms, `count(*)` 3.4 → 0.22, `avg(distance)` 6.1 → 0.24, joined with the documents 9.1 → 0.21, as a subquery or WITH table under a join 4.8 → 0.25, over a WITH table of distances 5.4 → 0.29; in a fresh process 16-48 → 1.2-1.7: HAVING's bounds on min(distance) go to WHERE, the keys of the best groups are found first and then the rest of these groups only (new groupbest.c), and ORDER BY … LIMIT goes into a subquery that groups by the least distance (pushlimit.c, guess.c, which guesses larger before it asks for all). fix: the nearest pairs of more than eight vectors, one of them without a direction, left out its rows of NULLs (since 15:46); `fullkey` of JSON keys in JSON5 spellings.
- 15:46 UTC (28 Dec) fix: `SELECT d.name, min(bm25(f)) … FROM f, c JOIN d … WHERE f MATCH … GROUP BY d.name ORDER BY round(…) LIMIT` over many hits crashed (since 11:18: the keyword search was taken for the large table that the others hang on). speed: related documents (`min(distance)` between a document's chunks and all others `GROUP BY` … `ORDER BY` … `LIMIT 10` 195 → 1.3 ms, joined with the documents 85 → 1.3, the nearest pairs 13 → 1.2, `max(1 - distance)` 171 → 1.6; 96,000 × 64): the vectors of the small side are fetched, a few searches guess how far away the last wanted row is, and the query runs with that distance as a cap, again with a wider one if too few rows come (new nearcap.c). New tools/probe_near_caps.py, unittests/sql/best_hit_per_name.sql.
- 14:17 UTC (28 Dec) fix: a search in a fresh process over a view or subquery that joins its table with another crashed (`SELECT * FROM (… chunks JOIN docs …) WHERE tenant = 3 ORDER BY distance`, since 05:08); another process went on seeing rows that a DELETE had taken, where the table's tree shrank to a page from an earlier commit (since stage 15; found by a new seed of `probe_procs`: such a root is written anew now); small tables' rows under `(0 OR a = 0) OR b = 1` as SQLite 3.55. speed: the best chunk of each document (`row_number() … rn`, `WHERE rn = 1 ORDER BY distance LIMIT`) as a nearest-rows search also after `SELECT *`, joined with the documents or under other conditions (new guess.c: the first rows, all if they were too few): 60,000 chunks 10-36 → 0.15-0.3 ms, in a fresh process 33 → 1; `ORDER BY distance LIMIT` over a UNION ALL whose columns differ in type 13.5 → 0.12. `tools/wrap_all.sh` asks searches, too, and reads tables through subqueries; new `tools/probe_lead_joins.py`.
- 11:17 UTC (28 Dec) fix: `SELECT *` over a view or subquery with a join and a correlated subquery among its columns gave NULL or 0 for that column from 512 rows on (since 25 Dec); a condition below `FULL JOIN … USING`, or one with a column of the query around, got lost before a LIMIT (since 27 Dec); LIKE and `COLLATE BINARY` conditions went below GROUP BY, PARTITION BY and DISTINCT of values that are equal but differ (4 and 4.0, 'a' and 'A'); conditions on renamed or computed columns of a UNION ALL view compare as each arm's own column; collations of view columns, window results and `ORDER BY 2 COLLATE …`; NaN of sum() and avg() is NULL; a recursion in a subquery ends when its reader has enough (next business day per row). Found by the new `tools/wrap_all.sh`, which asks each query of every probe again inside others (CTEs, views, correlated subqueries, 640,000 questions). speed: conditions of any kind go down through views on views and into UNION ALL arms (one customer of a view on a window over 400,000 orders 29 → 0.03 ms, a UNION ALL view joined 125 → 0.04, `cust < 100 OR cust = 500` on such a view 43 → 0.25), results that nobody reads are not worked out (`count(*)` of a view with formatted columns and a lookup 42 → 8.6 ms; unread.c), nor those of EXISTS. Rows of joins and of tables made in subqueries come in SQLite's order (`tools/probe_sub_order.py`: 87 of 2,400 differed, now 1 of 3,000).
- 06:33 UTC (28 Dec) reflection 54 (below); full benchmarks alternately with 27 Dec, in both orders: nothing slower; README and results.csv updated.
- 06:16 UTC (28 Dec) fix: `ORDER BY d DESC LIMIT` over a partial index gave the rows upwards after a query that had made an index of our own on d (small tables, since 27 Dec; every probe with a new seed found it); moving sums add only rows that a frame has, and old ones go before new ones come (`1 FOLLOWING AND 1 FOLLOWING`: no overflow, integers stay integers, as SQLite 3.55). speed: a short text is one job for the threads of the text model: one `embed()` 5% sooner, 1.5 → 1.1 ms where four processes share two cores.
- 05:08 UTC (28 Dec) speed: searches with joins in a fresh process: the best hits of a keyword search come from its postings in the file also before a join, and the nearest rows of a table are looked for with what its partners' conditions say of it (coldsets.c): 96,000 × 64, best 10 of 26,000 hits with their texts 56 → 1.4 ms, nearest 10 of one tenant's documents 95 → 2.9, nearest 10 among 13,700 hits 49 → 5.2. Fixed there, found by the new `tools/probe_cold_search.py`: too few rows (since long) and a crash (since 01:45) of `ORDER BY min(distance)` on tables still in the file.
- 04:16 UTC (28 Dec) speed: hybrid scores: a keyword search joined with the table of its texts (and that one's documents) is one query on that table, bm25() a value per row, put together with distances in blocks (new ftshits.c, starjoin.c): `ORDER BY 0.7 * distance + 0.02 * bm25(f) LIMIT 10` over 26,000 hits 9.4 → 1.7 ms, scores summed per document 8.3 → 1.4, with `snippet()` 10.5 → 2.2. `rank` compares like SQLite's NUMERIC column (`rank < '-0.5'` was true for all). New `tools/probe_keyword_star.py`; `tools/few_rows.sh --probes` runs every probe on a build with small thresholds (6 min).
- 03:08 UTC (28 Dec) fix: `WHERE NOT (b <> 5) ORDER BY b DESC, id` gave the ids downwards on small tables with an index on b (since 02:37; a walk that SQLite makes backwards was taken for sorted). Found by all probes against a build with small thresholds, which now runs before a change is pushed; 110 of them ok with two new seeds.
- 02:36 UTC (28 Dec) fix: `GROUP BY … ORDER BY min(round(distance, 1)) LIMIT` over a join lost the groups without any vector when more rows had none than the search took (since 01:45, found by `probe_search_joins` with a new seed; jointopk.c `drop_last`). Rows without ORDER BY come in SQLite's order again where a condition has fixed parts (`NOT (a >= 0)`, `5 IS NULL OR a < 5`; since 27 Dec): small tables are planned by WHERE as it was written, less what SQLite's own parser takes away (jointerms.c `jc_parsed`). New `tools/probe_errors.py` (errors in single rows, hidden or raised wrongly).
- 01:45 UTC (28 Dec) speed: the best chunk of each document (`GROUP BY … ORDER BY min(distance) LIMIT`) stays a nearest-rows search although some rows have no vector (2.7 → 0.22 ms, joined 10.9 → 0.20), the first row of each partition by column copies (11 → 4.5 ms), windows over joins with parent tables (14 → 3.5), scores per document by subqueries (24 → 6). Fixed, found by new seeds: `+name` in the first core of a UNION ALL lost its collation; `ORDER BY b LIMIT 5` hid an error (malformed JSON, vectors of other sizes) in rows it never looked at. New `tools/probe_vec_groups.py`.
- 00:39 UTC (28 Dec) cosine bounds by angles, not distances: exact and approximate searches near their rows read fewer lists (per search: top 1 26.6 → 12.7 µs, exact top 5 38 → 25); nearest rows among `x IN (SELECT …)`: a constant set is listed once per statement, a long one not looked up, no second test of rows found (per outer row 1.16 → 0.15 ms, 0.35 → 0.08; once 1.2 → 0.6)
- 23:22 UTC (27 Dec) joins of chunks with their documents as a search or a score on the chunks alone, also per outer row (starjoin.c `star_near`: time-decay score 16 → 2.3 ms, `d.tenant IN (…)` per row 0.6 → 0.2 ms); the loops' costs ask the vector index what a distance cap reads and count all equalities (joinown.c; 600 random statements 6.9 → 4.1 s); a kept plan is made again after 16 runs; distance caps before long `IN (SELECT …)` lists (8.7 → 1.9 ms)
- 19:27 UTC (27 Dec) an index on a filter's column no longer slows searches down: a range that keeps many rows goes by the vectors' lists, the condition tested on copies of its columns (960,000 rows, `day >= x`: 30-140 -> 0.25-0.6 ms; `count(*)` under a distance 10 -> 0.25); distances as values are worked out for whole blocks on all cores (`avg(distance)` 9 -> 2.4 ms, `ORDER BY 0.7 * d1 + 0.3 * d2` 12 -> 3.1, `(1 - d) * exp(-age)` 11.6 -> 1.7); EXISTS under a distance tries some rows first (15 -> 3 ms), as a list in joins 251 -> 1.6; MATCH tested row by row marks its rows. Fixed: a crash where statements side by side work with more than 8 expressions of a table (its copy was put out meanwhile), `WHERE CAST(x AS TEXT)`, which of equal rows come (small LIMITs, partial indexes, lookups per row: 0.8 -> 0.1% unlike SQLite). New: tools/random_search.py, probe_tie_rows, probe_vec_ranges, probe_vec_values
- 14:57 UTC (27 Dec) searches over joins ask first whether the join by its keys finds its few rows sooner than joining the nearest ones (within a document 0.9-3.4 -> 0.05 ms; `(SELECT min(distance) … WHERE f.q = q.id)` per row 3.3 ms -> 4 us); lists that depend on the row around (`c.id IN (SELECT … WHERE f.q = q.id)`) lead to the rows by key (> 10 s -> 8 ms); joins of 3-5 tables by a key they share come in SQLite's order of rows (88.4 -> 99.9% of 2,549 random joins; `a.k = c.k` derived, SQLite's cost model fitted to 10,000 of its plans), four tables 100 -> 0.06 ms; window keys of few different texts by a dictionary (118 -> 90 ms); tools/probe_row_lists.py, probe_join_keys.py in the gate
- 12:29 UTC (27 Dec) reflection 53 (below); two races between sessions that read (counters copied with a table's definition; the list of column copies searched without its lock, since star joins of 27 Dec) fixed; tools/races.sh (`-fsanitize=thread`, 2-3 minutes) in the gate, probe_server_reads.py with subqueries as lookups, partners without keys and vectors of the same kind; README benchmarks of 12:05 UTC; all modules and tools named in the documents
- 11:33 UTC (27 Dec) nearest rows and near pairs of the same kind (`JOIN b ON b.topic = a.topic …`): the rows that the index finds go through the int8 copy together, also in EXISTS and count(*) of a subquery, and the equality is a condition of each search for the nearest rows by min() or a window (20,000 rows of 128 dims in 10 topics: 2340 -> 253 ms, 2880 -> 251, 1150 -> 270, 1630 -> 280, 3030 -> 660); the MINIDB_ variables are read once per process
- 10:46 UTC (27 Dec) rows added behind a table that is in the file no longer make a commit write the whole table again (196,000 rows into 400,000: 169 -> 78 ms, 60 -> 20 MB); refactor: scan.c, eval.c, dml_change.c and coltree.c split (sources.c, evalin.c, dml_delete.c, coltree_make.c; same results and speed); the gate runs tools/warnings.sh and tools/macos.sh on the sources that changed (a function called open() would not have compiled on macOS); probe_colagg, probe_colexpr, probe_or_order and probe_exprs no longer report what is left open
- 09:33 UTC (27 Dec) `ALTER TABLE … ADD COLUMN … DEFAULT` leaves the rows in the file as they are (the column keeps the value of rows that end before it: `Column.fill`, docs/STORAGE.md; catalog format 5, which older programs refuse): a process of its own 0.8 s -> 2 ms at 500,000 rows, in a session that read the table 249 -> 33 ms; ADD COLUMN and DROP COLUMN make rows anew in chunks, column indexes stay (147 -> 33 ms); tools/probe_added_columns.py in the gate
- 08:40 UTC (27 Dec) the partners of star joins and of subqueries as lookups need no declared key any more: a column whose values are found all different will do (keyidx.c `key_found`, kept per version of the table), as in tables loaded from files (reports over 400,000 rows without any key: 73 -> 11, 133 -> 10, 55 -> 4 ms, sqlite3 160-600)
- 08:11 UTC (27 Dec) scalar subqueries that find one row by its key, `(SELECT region FROM store WHERE id = s.store_id)`, are columns as good as the table's own in grouped queries, filters and ORDER BY (starjoin.c `mapped_sub`; 300,000 rows: groups by one 24 -> 1.7 ms, sqlite3 115; filters 18 -> 0.1-1.7; the first query mostly 5-10 times faster, too), joins sorted by a column from beside the large table 20 -> 5-9 ms; fix: grouped joins by a UNIQUE text key missed rows whose key is a BLOB (since 01:00 today; found by the extended probe_star_join.py); fix: digits of a number behind the 19th or 20th are not read, as in SQLite (one unit in the last place, 1 of 2,000 such numbers); probe_upsert.py asks SQLite 3.45 where 3.55 answers otherwise
- 07:18 UTC (27 Dec) the nearest row of another table for each row written as `SELECT a.id, b.id, min(vec_distance(a.v, b.v)) … GROUP BY a.id` is a search per row (1,020 -> 59 ms; nearest_of_each in group.c); conditions compute only what decides them, as in SQLite (evaltest.c: behind a NULL side of AND and BETWEEN, before `OR 1`): a part that would fail there is no error any more; fix: vertical tab and form feed before a number in CAST AS INTEGER and the bit operators
- 05:59 UTC (27 Dec) partial and expression indexes with DESC items give their rows in that order, as SQLite's, also ties under ORDER BY (tables of up to 4,096 rows); an ignored row of `INSERT OR IGNORE … ON CONFLICT` uses up its AUTOINCREMENT number; tools/probe_bulk_keys.py in the gate (statements of 20 to 900 rows against every kind of unique key: would have found this morning's regression at once)
- 05:34 UTC (27 Dec) **fix of a regression of a988d82 (04:44 today)**: statements that write more than some 60 rows could leave equal values in a UNIQUE key that is known only when a row is checked (a generated column of the rowid, a DEFAULT in the place of a NULL): hashes of keys are made ahead only where the keys cannot change any more. The nearest pairs of two tables' vectors (ORDER BY their distance LIMIT k) are found by nearness, the k-th best pair so far says how near (10,000 x 10,000: 5,390 -> 74 ms); near duplicates by EXISTS 6,700 -> 116 ms, the nearest row for each of 1,000 280 -> 43-62; the int8 copy of smaller tables' vectors after 16 searches (one among 10,000 rows of 384 0.81 -> 0.30 ms)
- 04:55 UTC (27 Dec) many index lookups in one statement by integers go by arrays (colspans.c: events of the same user within the hour 154 -> 25 ms); INSERT OR REPLACE / OR IGNORE of many rows by a text key 110 -> 9-14 and 85 -> 57 ms (the largest rowid left is kept instead of looked for: it was quadratic; keys' places fetched ahead); constraint.c split (tablekeys.c, embed_batch.c). Beside sqlite3 on 70 analysts' and cleaning statements only ALTER TABLE ADD COLUMN, EXCEPT ... LIMIT and joins by long texts are slower now
- 03:46 UTC (27 Dec) joins with a second condition beside the equality that finds the rows, as in "each day with the day before" or "the week before", were 1.5-6 times slower than sqlite3's: now a level's other comparisons are tested on the column's copy for all rows found (joinbounds.c), several equalities, also with expressions, share one hash table (hashjoin.c), scalar subqueries by several keys are answered for all rows at once, and rows of one key that lie side by side no longer fool the estimates (300,000 rows, 60 per key: 890-2450 -> 105-320 ms, sqlite3 500-1300); window functions sort and compare by numbers that stand for the keys (winkeys.c: 95-125 -> 40-55 ms), rows of FROM subqueries and WITH tables lie in chunks (35 -> 22 ms); probe_join_bounds.py, probe_window_keys.py in the gate
- 02:02 UTC (27 Dec) reports over star joins further: DISTINCT (65 -> 7 ms), window functions over the groups (`rank() OVER (ORDER BY sum(x))`, totals), uncorrelated subqueries, and all of them in the server while others read; fix: rows missing where the sides of an OR read a table that comes later in the join, `(p.a = 3 AND r.a = q.a) OR (p.a = 4 AND r.b = 5)` with an index on p.a (old; the new row estimates uncovered it); probe_join_or.py with such ORs and CROSS JOINs; tools/all_probes.sh runs every probe with a new seed (7 min)
- 01:00 UTC (27 Dec) reports over a large table joined with others by their keys (sum of REALs by region, by category …) run on the large table alone, with lookups whose values are kept (starjoin.c: 500,000 rows 60-150 -> 2-26 ms; the first such query as long as before); fix: `expression IN (SELECT a NOCASE column)` compared as BINARY (since 00:14); tools/probe_star_join.py in the gate, with changes and rollbacks between the queries
- 00:14 UTC (27 Dec) joins of a large table with small ones that have conditions of their own: the keys that pass filter the large table's scan first (keyfilter.c: 500,000 rows with 125 of 5,000 80 -> 2.4 ms, by an expression 226 -> 12), long text lists tested by a bit first (9 -> 3.3 ms), rows per key from a sample that generated data cannot fool (a join by the wrong table 103 -> 3 ms); fix: groups of a FULL JOIN that WHERE makes an inner one had rows of NULLs (joingroups.c, old); tools/probe_key_filter.py in the gate
- 23:00 UTC (26 Dec) bulk changes of WITHOUT ROWID tables: the order found for the new rows also tells which keys are alone, so none is hashed, sorted input is not sorted again, and the table is merged instead of sorted (300,000 rows INSERT … SELECT 146 -> 70 ms, among as many others 339 -> 94, UPDATE of 50,000 keys 137 -> 33); probe_norowid.py with statements of up to 60 rows. Deep checks meanwhile: full checking run, fuzzer 10 min (6,260 scripts), few_rows.sh, 90 probes with new seeds: no difference
- 22:05 UTC (26 Dec) fixed parts of conditions go before they are planned (wherefix.c): `(5 IS NULL OR cat = 5)`, `cat = coalesce(5, cat)`, CASE, iif, NOT … use the index (nearest 10 of 100,000 vectors with such a filter 6.9 -> 0.05 ms); LIMIT 0 and WHERE 1 = 0 read nothing (norows.c: 5-290 -> 0.1 ms); fixes: wrong rows by (a, b) IN (a correlated SELECT) of more than 32 rows (a regression of 6293b21), unknown names in subqueries of UNION … ORDER BY … LIMIT and behind FALSE AND are errors again; tools/probe_where_fix.py in the gate
- 20:54 UTC (26 Dec) memory of correlated subqueries: what a run of a compound, of a query on a subquery in FROM (windows, DISTINCT, GROUP BY) or of an IN list allocates goes with it (20,000 runs over 300 rows: 100-1400 -> 11 MB, some ended with "needs more than 1536 MB" before) and later runs start from what the first bound (20-45% faster); tools/probe_memory.py in the gate; probe_own_index.py no longer counts ties
- 19:35 UTC (26 Dec) Queries on a UNION ALL (view, subquery, WITH table), alone or joined, go into its parts (fold_union.c), whose
  indexes, copies and searches then answer: two tables of 200,000 rows: count(*) 70 -> 0.1 ms, `… LIMIT 10` with any
  condition 9-87 -> 0.1; the nearest 10 of two tables with vectors 10 -> 0.6. **Two old crashes fixed**: `(subquery) NOT IN
  (0, 'b')` as a condition of a join with some rows; a correlated WITH table read twice at different depths. Also fixed: a
  result column's alias is known in the subqueries of WHERE, HAVING and ORDER BY; an UPDATE whose subquery reads the table
  through a view or a grouped subquery sees the rows changed before, where SQLite does; GROUP BY an alias or number that
  stands for a number, bound twice. Found by probe_nested.py with aliases and `--rows 40`, which was in no gate: now it is
  (both builds), as are tools/probe_union_all.py and probe_update_sub.py. New: tools/warm_shell.py (indexes and copies of
  our own before each query). unittests union_all, outer_alias, with_outer_names, update_through_view.
- 17:26 UTC (26 Dec) **Wrong order fixed** (since 13:38 today): on tables of up to 4,096 rows for which minidb had made an index of its
  own (joins had looked the column up), `WHERE e IN (…) ORDER BY e LIMIT n` gave the rows by rowid. Also: `ORDER BY x DESC`
  over such an index gave equal rows last to first (SQLite, which has no such index, sorts them), `max(x), id` the last
  row with the maximum; `b IN ('one')` with ORDER BY b DESC and an index walks forwards, as `b = 'one'` does.
  tools/probe_own_index.py (in the gate), and the gate now runs tools/few_rows.sh --short (a minute): a program that does
  from 4 rows on what others do from hundreds, with nine probes; it was what found this.
- 16:22 UTC (26 Dec) Searches filtered by other tables: a keyword search joined with tables whose conditions leave few rows starts
  from those rows (40,000 chunks: within one document 6.2 -> 0.15 ms, one owner's documents 6.4 -> 0.28, `rowid IN (SELECT few)`
  6.2 -> 1.3); a value in a JSON list (`'x' IN (SELECT value FROM json_each(tags))`, EXISTS) is an internal function (jsonhas.c:
  keyword 42 -> 2.4, count 42 -> 0.9, vector 9 -> 1.6 ms); what a costly condition said of a row is kept in joins (joinearly.c).
  **Wrong rows fixed**, found by the gate's random seeds: (1) old: a scalar subquery run for all keys at once grouped by the
  column's collation, not the comparison's (`(SELECT count(DISTINCT n) FROM t WHERE s.b = t.e)`, e NOCASE); (2) since 13:38
  today: a text column compared with an untyped column of an enclosing query (`x.b > o.d`) took its number for a text.
  New: tools/probe_search_filters.py, probe_collations.py (both in the gate), probe_affinity_lookup.py with all comparisons,
  lists, expressions and larger tables (now in the gate). unittests search_filters, sub_collations, untyped_bounds.
- 14:13 UTC (26 Dec) Copies of expressions' values are made at the first use, on all cores, when most rows need them (JSON filter
  8 -> 4-7 ms the first time, 0.1 then), judged by what the other terms of WHERE leave; terms on columns are tested before
  them wherever they stand. DISTINCT and count(DISTINCT x) from the copies (60,000 rows: 3.4 -> 0.35 ms, per group 7.6 -> 0.9),
  groups by texts of up to 16 bytes without looking at the rows (day 1.6 -> 0.5), `(a, b) IN ((1, 'x'), …)` on the copies.
- 13:38 UTC (26 Dec) Filters of searches, 60 ways to write them (60,000 rows x 64, all now 0.05-0.15 ms when asked again): the
  values of expressions (`json_extract(meta, '$.lang') = 'en'`, `lower(name)`, `LIKE`, `strftime`) are kept as column copies
  once they were worked out for a table's worth of rows (computed.c: 7-16 -> 0.1 ms; also sums, GROUP BY, ORDER BY … LIMIT:
  8-12 -> 0.3 ms; switch `MINIDB_FILTER_SCAN=stored`); texts are told by 16 bytes and a hash instead of 8 bytes (dates, URLs:
  0.6 -> 0.1, `url = …` 6.4 -> 0.4 on 100,000); lists over columns with NULLs, `x > (SELECT …)`, `price < '10'` on the copies;
  repeated filters of any shape are remembered. `-O3` for the files with array loops (gcc -O2 made SIMD code of few):
  vec1m_build 81 -> 66 ms, group_by -10%. **Row order fixed** (since 09:58): an index minidb had made for itself gave
  `k IN (SELECT …)` over up to 4,096 rows in another order than SQLite. `tools/probe_computed.py`, unittests computed.
- 12:08 UTC (26 Dec) Permission filters: `EXISTS (SELECT 1 FROM acl a WHERE a.doc = c.doc AND a.usr = 42)` over a large table is
  run as `c.doc IN (SELECT …)` where that finds few values (existsin.c), and a search joined with such a table starts from
  the narrow side (select.c join_first): searches by EXISTS 2-8 -> 0.2 ms, by JOIN 3-28 -> 0.3-0.7. **Wrong rows fixed**
  (old): a condition with a subquery that reads only `t.rowid` of the one table counted as reading no row, so
  `WHERE EXISTS (… a.doc = t.rowid)` could give none. New: `tools/rowid_shell.py` reads `x.id` as `x.rowid` for any probe
  (in the gate), `tools/probe_exists_in.py`, unittests exists_in.
- 10:54 UTC (26 Dec) Search, all ways to write it (new tools/probe_vec_forms.py, in the gate: 51 forms, same rows, none slower than 12 times the plain one): with the distance only in ORDER BY, a query vector from a joined row, a WITH table, a subquery or an enclosing query was not put in as a constant, so all distances were computed (40,000 x 32: 3.8 -> 0.14 ms; one search per row of another table 122 -> 1.4 ms for 50); also through CROSS JOIN and `ON q.id = 5`; the best chunk of each of the nearest documents by row_number() (wintop.c `rn_lead`: 2.2 -> 0.1 ms); `c.id IN (SELECT … ORDER BY distance LIMIT 3)` per query by lookups (joinor.c: 12,300 -> 2.4 ms); FROM subqueries that read the row around their query are folded (fold.c `star_out`). Bugs found by it: a join's `ORDER BY v NULLS LAST LIMIT n` gave the NULLs first where an index on v was walked; UPDATE … RETURNING gives rows by rowid, as SQLite; the index an UPDATE goes by counts WHERE's columns only; `x IN (5)` is `x = 5` for the order of joins. New tools/probe_window_lead.py; unittests/sql/vec_forms.sql, update_order.sql.
- 09:58 UTC (26 Dec) Joins by an OR or a list with columns (joinor.c): each side is looked up by its index, the rowid, a hash table or a range (20,000 × 20,000 rows: `u.y = t.b OR u.id = t.u` 20,843 -> 7 ms, LEFT JOIN 22,282 -> 13, `u.x IN (t.a, t.b)` 4,033 -> 3, users/messages by `u.id IN (m.sender, m.receiver)` 593 -> 0.9; sqlite3 8, 13, 4, 42); joinown.c counts such lookups; correlated subqueries on one table, too (sublookup.c: UPDATE with a count 200 -> 0.6 ms, sqlite3 137; EXISTS 44 -> 5). Order of the rows as SQLite's where nothing sorts them: constants put in the place of equal columns (`u.x = t.a WHERE t.a = 2`), lists out of ORs, ORs over several indexes at every level, loops walked backwards at every level: 590 -> 12 of 3,600 random joins in another order. New tools/probe_join_or.py (in the gate), unittests/sql/or_joins.sql.
- 08:49 UTC (26 Dec) small tables give the rows of an OR over several indexes in SQLite's order (its MULTI-INDEX OR: side by side,
  joinsides.c; what follows from ORs and lists of row values in the model of its planner: jointerms.c): of 24,000 random
  conditions 2 differ (before: two of three with such an OR). Speed: ORs of more than 256 sides 237 -> 0.5 ms, each side tests
  its own rows (300 cities 211 -> 1.6 ms), 10,000 pairs in `(a, b) IN (…)` 18 s -> 41 ms. `tools/probe_or_order.py`,
  unittests or_sides.
- 08:20 UTC (26 Dec) json_object(), json_array() and the json_group_… aggregates write their text at once (jsonput.c) instead of
  building a tree, and texts are marked as JSON only where the parser cannot see who reads them: 60,000 nested objects
  68 -> 19 ms (SQLite 21), json_group_array(json_object(…)) 47 -> 13. Sets of app-like queries (forum, bank, shop: 150
  statements on 100,000-300,000 rows) agree with sqlite3. Fuzzer on the new code: 8,064 scripts, 0 problems.
- 07:50 UTC (26 Dec) views, WITH tables and FROM subqueries with subqueries among their columns (posts with
  `(SELECT count(*) FROM comments …) AS n`) are folded into the query like others (fold_sub.c): the first 12 of 60,000 rows
  92 -> 0.07 ms, and rows come in SQLite's order. Scalar subqueries and EXISTS on one table whose rows an index finds are
  answered without a run (sublookup.c): 20,000 of them 18 -> 4.5 ms (SQLite 4.8), counts 15 -> 3.6, latest row 8 -> 1.9.
  Two warnings of other compilers fixed (tools/warnings.sh). `tools/probe_fold_subs.py`, unittests fold_subs, sub_lookup.
- 06:35 UTC (26 Dec) joins loop by the tables' real sizes also where the order of the rows shows (joinsort.c: all rows are
  found first and handed out as SQLite's loops would): `group_concat(name) … o JOIN l JOIN p WHERE cust = 5` 82 -> 0.13 ms
  (SQLite 100), window functions 85 -> 0.2, DISTINCT 45 -> 1.5, a LIMIT without ORDER BY 57 -> 0.2 ms; correlated ones, too.
  A correlated join over a large table asked 128 rows about its conditions in every run: 213 -> 50 ms for 20,000 runs. A row
  comparison gives an index range only if its other side reads no column, as in SQLite. unittests join_sorted, row_ranges.
- 05:40 UTC (26 Dec) correlated subqueries that join large tables loop by the tables' real sizes, too (joinown.c; the first run decides
  for all): `id NOT IN (SELECT part FROM o JOIN l … JOIN p … WHERE cust = c.id)` for 40 rows 3000 -> 1 ms, ORDER BY … LIMIT 1
  250 -> 1 ms, report 15 220 -> 1.4 ms (SQLite 33). Equalities whose sample finds no row are estimated by the column's values.
  Runs of a subquery for all keys at once are given up when they take 5 times as long as the runs before (`sub_run_all`; all
  pairs of two tables: 29 s and "too much memory" -> 0.8 s); the longest run does not count toward that decision (125 -> 33 ms);
  an index over rows in its order needs no sort (47 -> 15 ms). `tools/probe_sub_joins.py`, unittests sub_joins.
- 04:10 UTC (26 Dec) a warehouse-like set of 22 questions (8 tables, 300,000 order lines, scripts not kept)
  agrees with sqlite3 and is 1 to 4000 times as fast, but for one that never ended: a join written in every
  side of an OR, `(a.x = b.y AND …) OR (a.x = b.y AND …)`, tried all pairs; it joins by a.x = b.y now
  (over 30 s -> 0.05 s; WHERE and ON, parse_expr.c or_common_terms). Row numbers of a damaged WITHOUT ROWID
  file no longer overflow (fuzz_file).
- 03:15 UTC (26 Dec) wrong answers fixed, found by the gate's random seeds: in a file, count(*) with
  equalities on three columns of one index (`a = 1 AND b = 2 AND c = 1`) counted the rows of the first two
  (tools/probe_cold_counts.py, new, finds it at once); EXISTS (… json_each(outer.j) x WHERE x.value =
  outer.k) took the first row's array for all rows; OR REPLACE put a DEFAULT of another type into a STRICT
  column; a trigger body or foreign key action that writes a generated column is an error at once.
  Speed (300,000 rows): WHERE cust > qty * 100 12 -> 2.7 ms (conditions between columns and expressions on
  the column copies, colexpr.c), (a, b) > (x, y) 18 -> 7, upsert of all rows 181 -> 97 (bound once),
  percentiles 59 -> 27 (selection instead of a sort), replace() 29 -> 21, quiet errors no longer clear 1 KB.
- 01:49 UTC (26 Dec) speed: correlated subqueries with bounds on a value, several equalities, or
  ORDER BY … LIMIT 1 are answered from one sort of the inner rows (src/subranges.c, new; 200,000 to 300,000
  rows, before -> after): sum of the last 30 days per row 193 s -> 0.24 s; count of rows with the same two
  keys 16.8 -> 0.12; EXISTS (… b.item = a.item AND b.day = a.day AND b.id <> a.id) 2.9 -> 0.10; price valid at
  a day 0.16 -> 0.024. Sums of reals only where every order of adding rounds alike. LEFT JOIN …
  WHERE b.id IS NULL stops at the first partner (0.85 -> 0.20). WHERE of a join tests only the terms
  its lookups leave open (self join by id 38 -> 23 ms). tools/probe_sub_ranges.py, new. Wrong answers
  fixed: conditions on a UNION, INTERSECT or EXCEPT went into its selects although a column under CAST or
  + had a collation (SQLite does not then); a IN (SELECT …) on a UNION ALL is tested in each select, too.
- 00:49 UTC (26 Dec) speed (300,000 rows, before -> after): behind the columns of an index comes the
  rowid, so `b.cust = a.cust AND b.id > a.id` reads only those rows, in lookups, joins and correlated
  subqueries, as SQLite's plan does (the next row by id 1758 -> 594 ms, count of later rows 1703 ->
  458, NOT EXISTS 697 -> 280); ORDER BY text, date or computed value LIMIT 10 8.8 -> 1 (topkeys.c); joins on
  long texts with an index 520 -> 125 (a hash table instead, access.c hash_long_texts).
- 00:08 UTC (26 Dec) tools/few_rows.sh, new: the tests, around probes and gate probes on programs
  that do from 4 rows on what others do from hundreds or thousands (`ROWS_FROM(n)`, util.h): what
  would go wrong in large tables alone shows in the tests' small ones (3 seeds, 0 differ now). Wrong
  answers fixed: `a IN (SELECT textcolumn …)` over 2048 rows or more of a recursion or subquery whose a
  is an expression found nothing; INSERT … ON CONFLICT DO UPDATE of several rows that sets a key column of
  a WITHOUT ROWID table changed the wrong rows; JSON5 names with \uXXXX were "malformed JSON".
- 22:36 UTC (25 Dec) speed: pages of groups and different rows, many groups, set operations,
  bulk changes (300,000 rows, before -> after): SELECT DISTINCT a, b … LIMIT 5 44 -> 0.04 ms;
  GROUP BY note ORDER BY note LIMIT 5 120 -> 3 (src/topkeys.c: only rows with the k best keys);
  GROUP BY day, note HAVING count(*) > 1 222 -> 70, GROUP BY of texts and reals 110 -> 41,
  15 -> 3 (groupkeys.c, aggroups.c: up to 4 columns numbered from the copies; groupcut.c: HAVING
  and ORDER BY … LIMIT before the sort); UNION of ids 134 -> 29 (setops.c); WHERE x > 5 LIMIT 5 for the
  first time 4.7 -> 0.35 (no column copy for it); UPDATE of all rows 128 -> 45 (dml_plain.c);
  CREATE UNIQUE INDEX 188 -> 48. tools/probe_top_groups.py, new. Conditions on aggregates of a
  subquery go into its HAVING. Wrong answers fixed: after an UPDATE of keys of a WITHOUT ROWID table
  row by row, INSERT … ON CONFLICT could take a new key for an old one and drop the row;
  rank() OVER (… ROWS n PRECEDING) next to other windows numbered equal rows otherwise.
- 21:05 UTC (25 Dec) `--tables` for both around probes (the public tests' tables with other types,
  collations, constraints, keys), tools/probe_union_types.py and tools/around_errors.py (37,000
  broken statements: does the error fit SQLite's?), new. Wrong answers fixed: WITH RECURSIVE's
  columns took the affinity of the first select alone (a tree with a TEXT parent and an INTEGER id
  ended after its root); integers in a REAL column of a compound; a condition on a compound is
  tested as each select's own column compares, too; UPDATE OR REPLACE of a WITHOUT ROWID key;
  a LIMIT comes out of a UNION ALL only with equal affinities. Joins read inner tables that
  an index covers in its order. FROM WHERE …, t.* x and NATURAL without JOIN are syntax errors.
  tools/probe_recursion.py, new (0 of 80,000 differ): recursion goes by its columns' collations
  (duplicates, ORDER BY, the steps' joins); a graph walk written `edge e JOIN r` without an index
  8.7 -> 0.014 s; two reads of the table, aggregates and windows in a step, EXCEPT behind it are errors.
- 18:55 UTC (25 Dec) tools/around_changes.py, new: the public tests' tables with further
  indexes and triggers, and changes of all kinds between the tests' statements, vs sqlite3;
  over a million statements. Wrong answers fixed: on a table with a trigger, WITH in front of UPDATE,
  DELETE and upserts was not found in their WHERE and SET ("no such table"), and a subquery in SET ran for every row
  instead of once (UPDATE t SET n = (SELECT max(n) + 1 FROM t) numbered the rows; 6.7 ->
  0.055 s for 2000 rows and 100,000 read); ORDER BY name with SELECT *, f(name) AS name
  takes the column of *; a WITH table named like the table to change; changes() is 0 after
  a function failed in a change; an aggregate of the outer query in WHERE or ON is an error; UPDATE … FROM
  works on views. Partial indexes WHERE x IS NOT NULL serve `x <> 5`, `x + 1 > y` … (1.08
  -> 0.14 s); rows that ranges of expression indexes, COLLATE or LIKE find, and ORDER BY 1 with *,
  come in SQLite's order (92 -> 99% of such queries).
- 18:20 UTC (25 Dec) SELECT … FROM (SELECT … LIMIT n) ORDER BY x (or a window that sorts):
  SQLite merges the two, so that the LIMIT counts the sorted rows of all; minidb does the
  same now, under SQLite's conditions (src/fold.c limit_comes_out), through views, WITH and
  UNION ALL: tools/around.py puts a LIMIT into every query, 0 of 900,000 statements differ.
- 17:48 UTC (25 Dec) tools/around_vec.py, new: the same around the public tests of vectors, text
  models and hybrid search (sqlite3 gets the vector functions in Python, embed() from
  minidb): 60,000 statements, 0 differ. The ORDER BY of a subquery that is sorted or joined
  anyway is dropped, as in SQLite (its equal rows come as without it, and no sort).
- 17:15 UTC (25 Dec) tools/around.py, new: thousands of queries around every query of the
  public tests (in WITH, FROM, views, with groups, windows, joins with itself …) vs sqlite3;
  a million statements, and what it led to (tools/probe_using.py, probe_window_ties.py).
  Wrong answers fixed: JOIN … USING and NATURAL JOIN ignored a NOCASE or RTRIM column;
  row_number, lag, ntile … over GROUP BY numbered equal rows otherwise than SQLite (2% of
  such queries; groups take their directions from the window done first); json_array(c) and
  the like of a column c of a subquery, view or window put JSON in where SQLite puts a
  string, json_array(json_group_array(x) OVER ()) the other way round; a malformed JSON text that a
  subquery's or the query's own WHERE leaves out was still an error in a join's ON.
  `a.x IS b.y` finds its partners by index or hash table (30 -> 0.03 s) and in SQLite's
  order; subqueries and views with USING are merged into the query; equal rows of joins
  with ORDER BY … DESC come as in SQLite (now all of 11,000 with small tables).
- 14:25 UTC (25 Dec) random everyday queries on a file, a process each (tools/speed_fuzz.py
  --file): 28 -> 13 of 250 slower than sqlite3, process start included. A join finds the
  rows of a large table by the keys of a small one in one pass that keeps none of the
  others; a table without a row that passes ends the reading of the others; conditions are
  tested on the bytes of a row wherever they stand in WHERE (9.9 -> 2.7 ms); `id IS NULL`
  on a column without NULLs reads nothing.
- 13:25 UTC (25 Dec) a third serious fix in search: ORDER BY distance LIMIT with WHERE col
  IS NOT NULL AND …, without a vector index, let rows through that the rest of WHERE
  rejects if 512 rows or more had the same distance (or none). tools/probe_vec_topk.py
  had never searched its large tables (its INSERT failed); it does now, and it and seven
  other probes are in the gate. tools/probe_schema.py: random schemas with every clause,
  a process per statement, 60,000 answers, 0 differ now. Fixes from it: PRIMARY KEY columns
  of STRICT tables are NOT NULL; NULL keys that ON CONFLICT REPLACE gives their DEFAULT were
  placed wrongly in WITHOUT ROWID tables; an index of an expression compares texts by
  BINARY unless COLLATE stands outermost; RENAME COLUMN "null" replaced the word NULL in
  CHECKs and indexes; type mismatch on DEFAULT; details of the PRAGMAs.
- 12:55 UTC (25 Dec) random everyday queries again: a join with ORDER BY or GROUP BY of
  one of its tables and a LIMIT begins with that table, whatever the plan was (35 -> 0.5 ms),
  SELECT DISTINCT … ORDER BY … LIMIT keeps only the best rows (24 -> 1 ms), conditions,
  ORDER BY and LIMIT of a query over a view of UNION, INTERSECT or EXCEPT go into its
  halves (16 -> 1 ms), a constant that many rows of a table have is no way to look up its
  rows for each row of another one. ORDER BY terms that WHERE fixes are left out in joins.
- 12:10 UTC (25 Dec) two serious fixes that new seeds of the probes found: a search by a
  vector of zeros (cosine) over 16384 rows or more of which some have no vector wrote past
  its memory (crash or a wrong nearest row); a file with an index of more columns than its
  table (CREATE INDEX i ON t (a, a), or after DROP COLUMN) could not be opened again.
  Speed of random everyday queries (tools/speed_fuzz.py: three tables, 5-20 times
  faster than sqlite3 in all): DISTINCT that changes nothing is dropped (alike.c), DISTINCT
  and GROUP BY over joins with LIMIT read the first rows only, `a.b_id IN (SELECT …)` on a
  join is tested on the copies of the column and reaches the other table (11 -> 0.5 ms),
  count(DISTINCT x) in small groups 82 -> 24 ms, constants reach grouped subqueries
  through either side of the join condition, one radix sort for row positions.
- 10:06 UTC (25 Dec) a query in a process of its own that reads nothing but an index's first
  two columns (and the rowid) gets its rows from the stored index alone: 24 -> 5 us a
  lookup of 10 rows among 1M, joins that count partners x2.5. Fix: ORDER BY rowid DESC
  LIMIT n OFFSET m over more than a quarter of a table forgot the OFFSET when the table
  was read whole after earlier queries had passed through it (since 25 Dec 01:50).
- 09:18 UTC (25 Dec) in a process of its own: EXISTS over many outer rows reads the inner
  table once in passing (68 -> 17 ms, sqlite3 11), keys looked up one after the other in a
  stored index begin where the last one was found (a self-join 41 -> 11 ms), lookups are
  charged what they cost now. Fixes: min and max over moving frames keep the last of
  equal values, a REAL that passed through a frame leaves its sum REAL, a CREATE TRIGGER
  after a form feed was cut at its first ';', a byte order mark is a blank.
  tools/probe_mixed.py: 3 million rows of random SELECTs over odd values, 0 differ.
- 08:17 UTC (25 Dec) functions on odd values, against what SQLite 3.45 and 3.55 agree on
  (tools/two_sqlites.py; probe_exprs, probe_printf, probe_json: 2 million answers): min,
  max and nullif compare with the first collation among their arguments; quote, substr,
  unhex, trim's characters and replace stop at a zero byte; ceil('5.0') stays 5.0;
  round() above 2^52; `x IN ()` does not compute x; ESCAPE is checked before NULLs.
- 07:50 UTC (25 Dec) dates: a time zone in a modifier ('+01:00Z') is an error (NULL), what
  goes past the years 0-9999 stays NULL, '24:00' and '…-00:00' as in sqlite3
  (tools/probe_dates.py: 1.4 million answers in six time zones that SQLite 3.45 and
  3.55 agree on, 0 differ). parser.c, parse_expr.c, jsonv.c and func_date.c are split.
- 06:40 UTC (25 Dec) 700 hand-written statements over the whole of SQL and every keyword as
  a name in 32 places against sqlite3 (names of columns too): `x IN ((SELECT …))` is the
  query's rows, not its first value; columns of subqueries and WITH tables are called as
  written, rowid elsewhere as the INTEGER PRIMARY KEY; `IN main.t`, `IN function(…)`,
  INDEXED BY a missing index with a lookup by key, order of PRAGMA index_list.
- 06:20 UTC (25 Dec) changes of WITHOUT ROWID tables in a process each read only the rows
  around them (17-30 -> 0.2-0.6 ms at 200,000 rows). Fix: an UPDATE of the PRIMARY KEY of
  such a table with a trigger stopped after about 20 rows. tools/small_limits.sh runs five
  more probes with a process per statement against sqlite3.
- 06:10 UTC (25 Dec) exp/index_numbers-idle merged as default (CREATE VECTOR INDEX after a
  bulk load and a pause: 43 -> 1.4 ms at 200,000 rows). Fix: escapes in the keys of JSON
  paths and of `->` as in sqlite3.
- 05:30 UTC (25 Dec) what a change starts, in a process of its own: foreign keys'
  actions, triggers, upserts, UPDATEs of unique columns and commands of keyword tables
  no longer read their tables whole (12-124 -> 0.4-2.8 ms, sqlite3 0.3-4). Fixes: rowids given
  in multi-row upserts, deferred keys of failed statements, `INSERT INTO ft(ft, …) SELECT`.
- 03:00 UTC (25 Dec) a third schema (measurements WITHOUT ROWID, events, a tree,
  words; 47 queries) in a process each 353 -> 270 ms (sqlite3 467): the newest value of
  each sensor (a subquery as the key in ON) 47 -> 4 ms, with LIMIT 0.6; the order of
  WITHOUT ROWID rows is used by groups and joins. Fix: a DELETE whose foreign keys'
  actions touch a table with a missing parent is an error as in SQLite, also with no row.
- 02:20 UTC (25 Dec) exp/first_use-ahead merged as default (column copies made in idle
  time: group_by 0.078 -> 0.038 s, range 0.028 -> 0.022).
- 01:50 UTC (25 Dec) three races in the server, one of them a crash (a search reads
  vector lists that a session frees after a large INSERT: cache_retire), found by the
  thread checker with more seeds; tools/small_limits.sh keeps reports and takes random
  seeds. 55 queries on an order database in a process each: 704 -> 600 ms (sqlite3
  1,480): first rows that pass a condition, OFFSET by position, many rowids in one pass
  through the tree, conditions while rows are decoded. Fixes: the number after a
  negative first one in INSERT … ON CONFLICT, json_valid(x, 8) of a zero escape.
- 00:40 UTC (25 Dec) exp/embed_queries-together merged as default (texts of waiting
  queries in one batch: embed_query_minilm 0.51 -> 0.32 ms, searches by text x1.3).
- 00:20 UTC (25 Dec) everyday joins, in memory: the first rows of the table that
  ORDER BY … LIMIT names lead (lead.c), and plain queries take the order of loops by
  real sizes, too (joinown.c, join_sorted): posts with their number of comments, newest
  20: 115 -> 0.9 ms (sqlite3 82); comments of posts with a condition: 11.5 -> 0.11 (14).
  In a process per query a condition without an index finds its rows by a pass that
  keeps none (cold_join.c): 29-70 -> 1-17 ms (0.9-14). ORDER BY n DESC, n: a repeated
  term is dropped. tools/probe_cold_join.py --memory: 45,000 queries as sqlite3.
- 22:50 UTC (24 Dec) four bugs in statements on tables that were not read yet (a
  process of its own, > 4096 rows): a transaction that deleted the last rows and then
  inserted replaced row 1 (since 21:40 UTC); INSERT OR REPLACE of a NULL that becomes
  a UNIQUE column's DEFAULT doubled it, DELETE of all rows made AUTOINCREMENT begin
  at 1 again (both since 21 Dec); a keyword search by rank with
  further conditions missed rows (since 12:40 UTC; tools/probe_fts_cold.py).
  exp/vector_text-digits merged as default (vectors in answers 3x, as text 16x faster,
  the same bytes). EXISTS over joins as a set (512 -> 134 ms on a file), ORDER BY
  created DESC, id LIMIT 20 of rows in time order 58 -> 38 ms.
- 21:40 UTC (24 Dec) writes of a process per statement (cold_write.c, cold_txn.c,
  table_for_def): with subqueries, FROM, SELECT, without an index and in transactions
  they read what they need of a large table (30-70 -> 3-9 ms at 200,000 rows), RENAME,
  DROP INDEX and ADD COLUMN no row (34-209 -> 3-7 ms). Two bad bugs on the way, both
  from 21 Dec: UPDATE … FROM on a table that was not read yet changed nothing or
  crashed; INSERT … SELECT from such a table stored damaged texts if a foreign key or
  a trigger ran a statement between. tools/probe_cold_write.py has transactions,
  foreign keys, FROM; unittests/file tests several processes on one file.
- 18:20 UTC (24 Dec) joins and lookups of a process per query (cold_join.c, lead.c,
  cold_index.c): ORDER BY … LIMIT of a join, also with GROUP BY, begins with the
  first rows of the table it orders by (200,000 posts: 38-295 -> 0.1-3 ms), counts
  from an index's entries, indexes stored again when a few hundred changes all over
  the table made them old (every lookup read the table: 20-100 -> 2-3 ms). Fixes:
  LEFT JOIN p … WHERE p.x IS NULL, ORDER BY … LIMIT along an old index; JSON of
  1000 levels, Inf / QNaN / SNaN, json_error_position() as sqlite3.
  tools/probe_cold_join.py. exp/vector_scan-prepared dropped (a shift of work).
- 16:30 UTC (24 Dec) exp/commits-wide merged as default (INSERTs of many rows or of
  texts that wait share a sync: vec_index_insert 0.056 -> 0.041 s, embed_docs_potion
  0.051 -> 0.041). Aggregates and GROUP BY keys that are computed (products, CASE,
  FILTER) from the column copies (colexpr.c): 200,000 rows 15-26 -> 3-7 ms (sqlite3
  12-170); IN over an indexed column of a large table by lookups, GLOB and instr()
  as LIKE. Fix: min() over an index in a file counted NULLs as found (the explorer's
  find, probe_cold_ends seed 122404).
- 16:20 UTC (24 Dec) correlated subqueries and updates (a second set of
  everyday queries next to sqlite3): runs after the first start from what that
  one bound (select.c run_again) and give their memory back: an EXISTS with a
  join over 200,000 rows no longer fails (too_complex), others 2-3x faster;
  views and subqueries in FROM of a correlated subquery are stored once (2,000
  rows: failed -> 12 ms); a subquery's value is a lookup key in WHERE and ON
  (3.2 s -> 3 ms); json_each per run 99 -> 23 ms; UPDATE with a subquery on its
  own table 180 s -> 0.24 s (dml_self.c); ORDER BY … LIMIT of joins by partial
  and collated indexes 60 -> 0.06 ms; a load of documents 1552 -> 1009 ms.
  Fixes: a window query's WHERE reading two levels out, EXISTS on the table an
  UPDATE changes, max() among equal NOCASE texts. tools/probe_rerun.py.
- 14:10 UTC (24 Dec) speed of filters: conditions with OR, NOT, IN (a list, a
  subquery), BETWEEN, IS, coalesce(), % are tested on the column copies, block
  by block (coltree.c): 200,000 rows 10-17 -> 0.7-2 ms (sqlite3 5-12), vector
  searches with them 3 -> 0.3 ms; json_extract, ->> and json_valid read the
  text without a tree (jsonskim.c: 110 -> 30 ms for 200,000, sqlite3 55-90),
  json_each per row 62 -> 12. Fixes: NOT INDEXED and INDEXED BY decide the
  order of the rows as in SQLite; `x -> '[0]'` is a path.
- 13:36 UTC (24 Dec) speed of vector searches as applications write them
  (tools/probe_vec_shapes.py's queries on 20,000 x 384, 200 of them: 1.0 -> 0.5 s):
  the nearest for each row of another table by row_number() OVER (PARTITION BY
  a.id …) as one search per row (nearest.c: 940 -> 40 ms for 200 rows); joins
  on a distance with conditions on either table (the planner puts the larger
  table inside: 50 -> 1 ms); conditions on distances last, also on columns of
  folded subqueries; numbers on rounded scores (score.c); slow conditions
  tested on the nearest rows first; round() without printf.
- 12:40 UTC (24 Dec) speed of keyword searches as applications write them
  (tools/probe_fts_shapes.py's queries on 10,000 documents: 200 of them 2.8-4.1 s
  -> 0.4 s, sqlite3 2.6): ORDER BY rank LIMIT k with further conditions tests the
  best rows first (4.8 -> 0.4 ms), count(*) of a MATCH from the postings (3.5 ->
  0.1 ms), MATCH by a text of an enclosing query or of another table of a join
  (access.c LP_MATCH: 60 -> 1 ms), snippet() only for the rows of the answer
  (collect.c: sort keys first), rank in joins from the forward index.
- 12:10 UTC (24 Dec) keyword search as applications write it: MATCH by the
  table's name when it has an alias, rank / bm25() / highlight() in subqueries
  that run again (both were errors), rank of a LEFT JOIN's missing row is NULL;
  the rank function can be set (INSERT INTO t(t, rank) …, rank MATCH 'bm25(10, 1)').
  Speed: bm25() with weights from the postings: 200 searches of 200,000 documents
  6.6 -> 1.0 s, one in a process of its own 148 -> 19 ms. Fix: word pairs are
  made when a load ends, not in the searches (keyword 0.036 -> 0.015 s, hybrid
  0.057 -> 0.013). The dump of an SQLite database loads, with fts5 tables (restore.c).
- 11:56 UTC (24 Dec) TEMP tables, views and triggers are a session's own
  everywhere (temp.c): in the server, TEMP triggers on stored tables, over USE
  BRANCH; changes to them take no lock. sqlite_sequence can be written.
  tools/probe_temp.py, probe_triggers.py --temp: 300,000 statements, 0 differ.
- 08:34 UTC (24 Dec) settings (pragma_settings.c): PRAGMA user_version and
  application_id are kept in the database, with transactions and branches (the
  way applications number their schema; both answered nothing before);
  query_only refuses writes; journal_mode, synchronous, cache_size … answer
  as SQLite does and change nothing.
- 11:28 UTC (24 Dec) FULL and RIGHT JOINs become LEFT and inner joins where
  WHERE allows it (75 s -> 0.1 ms for one of the probe's); conditions with a
  subquery in an ON are tested early; a join ends when a table has no row for a
  constant key.
- 08:14 UTC (24 Dec) ALTER TABLE … RENAME rewrites triggers as SQLite does
  (trigger_names.c; tools/probe_alter.py has triggers now: 210,000 statements,
  1 differs); UPDATE t AS x, DELETE FROM t AS x, INSERT INTO t AS x, INDEXED
  BY there; a trigger that names what is not there fails before anything is
  changed; the same key written twice is one index. Speed: grouped joins of
  small tables 180 -> 9 us (a table was sorted for nothing since 07:48).
- 07:48 UTC (24 Dec) WITHOUT ROWID tables (labels.c: rows in PRIMARY KEY order;
  tools/probe_norowid.py: 110,000 statements, 0 differ), and rows without
  ORDER BY as SQLite gives them in more cases: IS NULL, IS NOT NULL, IS;
  indexes with DESC (also in joins); GROUP BY and DISTINCT of several columns;
  UPDATE OR IGNORE. The planner is in three files now (jointerms, joinloops,
  joincost). tools/probe_orders.py: 0.08% of queries in another order (before:
  8%). Fix: ON CONFLICT DO UPDATE without a target took the oldest of several
  unique keys that a row breaks, SQLite the newest: another row was changed.
- 06:55 UTC (24 Dec) functions agents try: generate_series, median,
  percentile, percentile_cont/_disc (also over windows), like(), glob(),
  if(), unistr(), iif of any length, dates with 'end of month' and
  'weekday -5'; coalesce and iif compute only what they need. A script of 44
  forms and 4,000 random calls against SQLite: no new difference. Fix: what a
  BEFORE trigger had changed before INSERT OR FAIL failed on its first row was
  not written to the file (found by the triggers' probe through a server).
- 06:22 UTC (24 Dec) foreign keys (fkey.c …): REFERENCES and FOREIGN KEY were
  skipped and lost; now kept, shown and, after PRAGMA foreign_keys = ON,
  enforced as in SQLite (all actions, deferred, to the table itself, DROP
  TABLE). tools/probe_fkeys.py: 3 million random statements, 0 differ (also a
  server, files, a process per statement). Actions run for all rows of a table
  at once where nobody can tell: a tree of 100,000 rows goes in 13 ms (row by
  row 806, SQLite 235). NEW.x and OLD.x in triggers have their column's collation.
- 05:05 UTC (24 Dec) speed: a search parsed its query vector's text twice (once
  for the index, once for the distances shown): 60,000 rows 68 -> 61 us a
  search; an ORDER BY term written out as in the result list is computed once
  (distance twice: 79 -> 61 us; ORDER BY sum(v): 16 -> 11 ms).
- 04:33 UTC (24 Dec) CREATE TRIGGER (trigger.c) and fts5 tables with external
  content (content = 'docs', 'rebuild', 'delete', 'delete-all'): the usual
  way to a keyword index over an existing table works now. Triggers run
  statements inside statements, row by row; tables without cost nothing.
  tools/probe_triggers.py: 600,000 random statements against SQLite, also
  through a server, with parameters, a process per statement and on files:
  0 differ but one (a subquery SQLite runs once per statement).
- 03:34 UTC (24 Dec) proposal merged: exp/vector_index-tables (first codes scanned
  by tables: searches below recall 1 x1.35-1.55 on processors without AVX-512
  VPOPCNTDQ, default there; with it level, planes stay). Unit tests are in the
  gate now (test_realtext had failed unseen for an hour).
  exp/vector_index-qplanes merged as default, too (the query's planes with
  AVX2: 1.9 us less per search below recall 1, 60,000 rows x1.06-1.10).
- 03:09 UTC (24 Dec) a REAL as text has SQLite's digits, all of them (2.6
  million numbers of 11 classes, before 1-7% of a class differed;
  tools/realtext.py, in the gate). HAVING on GROUP BY keys: comparisons
  become part of WHERE (HAVING k = 17, 200,000 rows: 1.8 ms -> 10 us, by the
  index), others are checked before the sums are finished, so groups they
  drop cannot overflow (tools/probe_having.py: 75,000 queries, 0 differ).
  A damaged row count in the file could make a DELETE run for hours
  (bt_slice says now when rows are missing; fuzz_file.py damages inner nodes).
- 01:55 UTC (24 Dec) proposal merged as default: exp/vector_index-relsample (the
  estimate's sample relative to its lists' means: searches below recall 1
  x1.03-1.09, 200,000 rows now by groups, too).

## Reflection 48
2026-12-25 01:50 UTC, reflection 48 (same run, 10 commits since the last).
- Deep checks: full checking run 6388/6388, fuzzer 10 min (7,944 scripts, 0
  problems), arm64, macOS, 35 methods, warnings: ok. small_limits.sh: three races in
  the server (fixed); one failure under load was a test's limit of 10 ms.
- Four bugs that lost or doubled rows in a day, all in code for a process per
  statement (21-24 Dec), and all found by making a probe wider, not by tests: the
  probe wrote no NULL into a column with a DEFAULT, deleted no last rows, had no
  AUTOINCREMENT. A new path needs its probe to make every clause of the statement.
- A check with one fixed seed proves little: the thread checker had run a dozen
  times with seed 5 and never met the race that seed 9 and 16 show at once.
- Gains: a second schema (orders, items) showed at once what the first one no longer
  did: 20 of 55 queries slower than sqlite3 in a process each, none in memory.
- Wasted: lead.c for joins in memory was written a day after the one for files,
  though both choose the same rows: think of both when a plan is new.
- Next: 1. a third schema (measurements over time, trees, text keys: done);
  2. EXISTS over many outer rows in a file; 3. foreign keys' actions on stand-ins;
  4. the server's sessions with the probes that now run on files.

## Reflection 47
2026-12-24 19:10 UTC, reflection 47 (same run, 9 commits since the last).
- Deep checks: full checking run 6388/6388, fuzzer 10 min (7,696 scripts, 0
  problems), arm64, macOS, all methods: ok. small_limits.sh found a data race
  under the thread checker (narrow.c read what a commit writes, only for an
  estimate; since 21 Dec), warnings.sh four variables gcc 12 may warn about, one
  of them only since a function next to it moved: both fixed.
- Gains: everyday queries next to sqlite3, in one process and in a process each
  on a file (day.py, coldj.py in /tmp, now tools/probe_cold_join.py): whatever is
  10x slower is a hole in a plan, not a slow loop: 20-300 ms -> 0.1-3 ms each.
- probe_cold_join.py found two wrong answers in its first ten seconds, both older
  than the step it was written for (LEFT JOIN … WHERE p.x IS NULL in a process of
  its own). probe_cold.py has LEFT JOINs and IS NULL, but never on the same table.
- Returning kind of failure: what changed since an index was stored. Rows that
  count though they lie elsewhere, and indexes that age by pages while the rule
  counted rows. A probe on a file has to change rows of all pages now and then.
- Next: 1. the same everyday queries for writes (done) and for the server; 2. the
  leading table's first rows for joins in memory (done); 3. EXISTS with a join in it
  over a table in the file (done); 4. `(a, b) IN (SELECT …)` by an index.

## Reflection 46
2026-12-24 12:10 UTC, reflection 46 (same run, 22 commits since the last).
- Deep checks at 11:17 UTC: full checking run 6388/6388, fuzzer 11 min (8,053
  scripts, 0 problems), damaged files, small_limits, threads, arm64, macOS,
  all methods: ok. warnings.sh found variables another gcc may warn about
  (fixed), small_limits.sh a query that took 75 s (FULL JOIN, fixed).
- Wasted, and worse: my speed step b2a513e moved work out of the load into the
  first searches. The quick benchmark (20,000 documents) said "level"; the full
  one was 2.5x slower on keyword and 4x on hybrid for an hour and a half, until
  the explorer wrote it down. Rule (docs/DEVELOPMENT.md): after a change to what
  is made when, run that group of the FULL benchmark, `bench.py --only …`.
- Gains: probes that write queries as applications do (probe_fts_shapes.py)
  found in its first minute that `FROM docs_fts f … WHERE docs_fts MATCH 'x'` and
  every subquery with rank or bm25() that runs twice were errors, since stage 8.
  Older probes varied the query text, never the way the table is named.
- Returning kind of failure: names. Aliases, hidden columns, NEW, keywords, TEMP:
  each module had its own idea of what a name reaches.
- Next: 1. shapes for the other parts (JSON, dates, windows as applications write
  them); 2. a rule in tools/ab.py or gate.sh that runs the full keyword, vector
  and hybrid benchmarks when their sources changed; 3. the explorer's pair_runs;
  4. ORDER BY a.id, b.id LIMIT k over a cross join reads a whole group.
