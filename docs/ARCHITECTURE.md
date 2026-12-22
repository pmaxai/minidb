# minidb architecture (C17, libc/POSIX only, one `.c`/`.h` pair per module in `src/`)

## Pipeline

`stdin → reader → lexer → parser (AST) → bind → executor → output` over
catalog, storage and models. No separate planner: access paths are chosen
when a scan starts (`scan_narrow`: rowid, column-index and range lookups;
`access.c`: per join level; `access_plan_semi`: level-0 semi-join filter
for `a.x IS NOT NULL OR b.y IS NOT NULL`, from the column copies, by binary
search when the column holds ascending integers) and WHERE/ON still run on every
row found. Top-k pushdowns in `select_buffered`: `scan_rank_topk` (fts5
`ORDER BY rank LIMIT k`) and `scan_vec_topk` (vecscan.c) shrink the
scan to the rows that can reach the first k. Each decision calls
`plan_note` (exec.c), which EXPLAIN QUERY PLAN collects (`Db.plan`).

| Module | Job |
|---|---|
| `main.c` | command line, loop over statements |
| `reader` | splits input into statements as soon as a `;` arrives (respects strings, quoted names, comments; finds the next special byte 16 at a time with SSE2); tracks line/column of each statement |
| `lexer` | tokens with byte offsets (a 256-byte class table; `( ) , ;` on an inline path); keywords are bare identifiers matched case-insensitively by the parser |
| `parser` / `parse_ddl` / `parse_expr` / `parse_int.h` | statements (parser.c: queries, DML, dispatch; parse_ddl.c: CREATE/DROP/ALTER) and Pratt expression parser with SQLite precedence (parse_expr.c) → `ast.h`; INSERT rows of plain literals become `Insert.lits` values (no Expr nodes; `parse_literal_row` reads such rows straight from the text, the token path takes the rest); limits → `too_complex`: expression height 1000 (`Expr.height`, chains and subqueries count), queries nested 200 |
| `eval` | expression → `Value`; operators with SQLite NULL/overflow/numeric rules; comparison affinity; `x IN (SELECT …)` / 8+ constant IN lists → per-statement hash set (`Expr.in`) |
| `functions`, `func_more`, `func_printf`, `func_date`, `func_json`, `jsonv` | scalar function tables (name, arg counts, C function, `nondet` = never cached as constant): core and vector functions; math/char/concat/…; SQLite's printf (own float digits: 18-19 digits by binary exponent, rounded to 16); date/time (SQLite's julian-ms model, every modifier); JSON on a parsed tree (`jsonv`: JSON5 input, canonical output, lazy path steps, edits, each/tree walk with binary-JSON ids); JSON subtype = a per-statement set of text addresses |
| `requests`, `prep`, `keyed` | `--requests` JSON lines: the usual shapes read without a JSON tree, params become literals (`Params`, `Expr.bound`), `many` rows of an INSERT = one multi-row INSERT; prepared statements keep their syntax tree as an image put back before each run (`prep.c`); `SELECT cols / count(*) FROM t WHERE id = n` answered without planner (`keyed.c`) |
| `pragma`, `upsert`, `view` | `PRAGMA vector_recall` (process-wide target); RETURNING (rows kept in `Db.ret` with refs) and ON CONFLICT (row by row in a statement savepoint: find the conflicting row, DO UPDATE runs an `Update` by rowid); views = catalog tables with `view_sql`, run into a temp table in FROM |
| `aggregate` | count/sum/total/avg/min/max/group_concat/string_agg state machines; argument counts checked at bind; `f(x ORDER BY k)` keeps inputs + keys, sorts and feeds them in `agg_final` (DISTINCT first, in input order, as SQLite) |
| `catalog` | in-memory tables (rows = one malloc block each), affinity rules, CAST |
| `vector`, `distance`, `textutil` | JSON ↔ vector; area `distance` (scalar_f64, avx2_f64, avx2_f32b = default with AVX2, avx512_f32b, neon_f32b = default on ARM64); UTF-8 decode/length/offset, LIKE and GLOB matchers |
| `exec`, `dml_insert`, `dml_change`, `exec_table` | `exec.c` owns `Db` and runs one statement: parse, `store_begin`, dispatch, commit, print; INSERT (with upserts) / UPDATE and DELETE / CREATE and DROP TABLE (`dml.h`); `exec_int.h` is the executor-internal header |
| `bind` | name binding against a `SourceList`: column refs → column index (one table) or wide-row offset (joins), `t.col`, rowid names, ambiguity, result aliases in WHERE/GROUP BY/HAVING; collations as SQLite (`set_collation`: `Expr.coll`/`has_coll` per node, explicit COLLATE flows up leftmost-first, a column's only through CAST and unary +; comparisons: explicit left, explicit right, column left, column right) |
| `scan`, `narrow` | FROM list: opens sources (tables, CTEs, FROM subqueries, table functions, system tables) as tables, USING → ON, fts5 `t('q')` → `t MATCH 'q'` (`fts_table_call`), nested-loop join iterator (`Scan`, INNER/LEFT/CROSS); one-table narrowing (`narrow.c`; rowid / column index: =, IN lists, ranges; `Scan.exact` when WHERE is just the `=` or numeric range term, so it is not tested per row; dense rowids found by one probe); CTE materialization incl. WITH RECURSIVE |
| `select`, `collect`, `covering`, `group`, `window` | SELECT pipeline (results go to a `RowSink`: output, INSERT buffer, later subqueries): scan → WHERE → [group] → [windows] → project → [distinct] → [sort] → offset/limit (collect.c: Collector, merge sort; covering.c: scans in an index's order; group.c: GROUP BY; window.c: `window_finish` keeps rows or groups, does windows last to first as stable sorts, then per partition ranking functions, lag/lead/first/last/nth_value and aggregates over ROWS/RANGE/GROUPS frames with EXCLUDE (`frame_bounds`), values in `EvalCtx.win_vals`); subqueries bind when first run, and after a query the ones that never ran are dry-run (`check_unrun`, `Db.dry`: no rows, nothing cached) so their name errors are reported as SQLite's prepare does |
| `schema` | `minidb_schema` (CREATE texts rebuilt from the catalog) and `--describe` (`db_describe`); tables and indexes in one creation order (`catalog_next_seq`: `Table.seq`, `TableKey.seq`, vector index seq; kept by clones, written after the catalog record's fts5 part) |
| `compound` | UNION [ALL]/INTERSECT/EXCEPT over cores chained by `Select.next`; ORDER BY/LIMIT on the wrapper; equal rows and column affinity chosen as SQLite |
| `cte`, `astwalk` | WITH RECURSIVE as SQLite's queue (cte.c: FIFO or ORDER BY heap, LIMIT/OFFSET, several cores; rows on demand for a simple LIMIT reader: Table.gen); astwalk.c: tree questions (does a subquery read table t) for UPDATE's progressive SET |
| `tablefunc` | table functions in FROM (`read_vectors`, `json_each`, `json_tree`) → temporary Table; args reading earlier FROM items make it lateral (`Source.lateral`: re-run per row in `level_start`, no reordering) |
| `vindex`, `ivf…` | CREATE/DROP VECTOR INDEX, `VecIndex` objects; inverted files (ivf_int.h: layout; ivf.c: k-means and placing rows, on AMX tiles when there are any; ivf_lists.c: the lists' copies of the members' codes; ivf_sync.c: kept up to date row by row). A search walks the lists by a bound (ivf_search.c: exact) or, for `ivf_est`, by what is expected in them (ivf_walk.c), with 1- and 3-bit codes (ivf_bits.c), bytes (ivf_bytes.c) and the statistics made with the index (ivf_est.c, ivf_est_make.c); `ivf_calib` is `ivf_probe`'s recall curve |
| `colcache` | area `filter_scan`: contiguous copies of columns (kind + 8-byte number, or a text's first 8 bytes big-endian; blocks of 4096 rows, synced by Row pointer, refs held; a byte copy too, so blocks of small integers are filtered 64 rows per AVX-512BW compare); `colcache_filter` turns leading `col op number` WHERE terms into row positions for scans (scan.c cc_next), the vector top-k, the semi-join list; aggscan.c: count/sum/avg/min/max over a whole table, an exact index/rowid slice (copies kept in the index's order: `colcache_view_ordered`) or a WHERE of numeric column terms, without GROUP BY or with GROUP BY on 1-2 integer keys (col / col % c / col / c) or a text column (group ids first, then one loop per aggregate; text min/max by prefix), read the copies by position; `scan_col_topk`: ORDER BY a numeric column LIMIT k visits only rows at least as good as the k-th best; `colcache_view_cheap` syncs a stale copy only when wanted twice at one table version; after a DELETE the copies close their gaps (`cc_close_gaps`, as vcache) instead of reading every later row again; the number columns of a table with vectors are copied right after a bulk load, and the last answers of a filter are kept per table version |
| `vecscan`, `vcache…`, `vclusters` | vector top-k pushdown: `ORDER BY vec_distance_*(col, const) LIMIT k` without an index: through the clusters that a bulk load made (vclusters.c: an ivf of its own per column, taken over by CREATE VECTOR INDEX); else WHERE in the main thread, int8 bounds from the column's vcache (vcache_scan.c, kernels in vcache_kern.c) and exact distances on all cores; the executor re-ranks what can reach the first k (identical answers) |
| `rowslots` | numbers for a table's rows that stay while others come and go: what indexes in memory (ivf, keyword index, vcache) are kept by, and brought up to date with |
| `constraint` | DEFAULT/NOT NULL/CHECK/PRIMARY KEY/UNIQUE, INTEGER PRIMARY KEY = rowid (`Table.ipk`); constraint texts stored in the Table and re-parsed once per statement (`Cons`); `cons_check` checks all new rows of INSERT/UPDATE/ADD COLUMN before anything is stored (OR IGNORE/REPLACE); 16+ new rows → statement-scope key hash; fewer: rowid by binary search, keys from `Table.keyidx` (per unique key: key bytes → Row*, kept valid across appends and `table_for_write`, moved into transaction copies, rebuilt only when the last build paid off; also upsert targets); keys tried in SQLite's order (rowid, newest key first) |
| `index` | CREATE [UNIQUE] INDEX / DROP INDEX: unique index = enforced key in `Table.keys`, plain index in `Table.indexes` |
| `colindex` | column indexes: row positions sorted by an index's columns then rowid, with an order-keeping 8-byte prefix of the first key per position (searches read rows only on equal prefixes), cached in the Table, rebuilt when wanted twice at one `Table.version` (CREATE INDEX, appended rows and UPDATEs of other columns keep it valid: rows appended since are tested one by one, `with_tail`; a DELETE notes its rows as pending, `colidx_deleted`, taken out at the next lookup; clones share the positions, refcounted); rowid-order check cached the same way |
| `access` | join levels: rowid / column-index lookup keyed by an ON (or WHERE, not LEFT) term over earlier levels; level 0 by constant WHERE terms incl. rowid ranges; temp tables (`Table.auto_index`: CTE / FROM-subquery results) get automatic plain indexes when the comparison converts none of their values; inner joins of up to 4 tables loop in the cheapest order under SQLite-like estimates (`access_plan_order`, `Scan.ord`; LEFT JOINs that WHERE null-rejects count as inner); IN-list lookups on the outermost table |
| `alter`, `alter_col` | ALTER TABLE ADD COLUMN / RENAME TO; RENAME COLUMN / DROP COLUMN (CHECK texts rewritten via the lexer) |
| `branch` | CREATE/USE/DROP BRANCH, `minidb_branches`, `--branch`: main is branch 0; the current branch's tables/vector indexes are `Db.catalog`/`Db.vindexes`, other branches keep theirs in a `Branch`. In memory a new branch = `table_clone` per table (rows shared, `Row.refs`); in a file it names the source's catalog record, and its tables start from rows already in memory (docs/STORAGE.md "Branches") |
| `txn` | BEGIN/COMMIT/ROLLBACK/SAVEPOINT in memory: a stack of catalog snapshots (level 1 = `snap_tables`), a table is copied (rows shared, `Row.refs`) before its first change at a level (`Table.txn_level`); popping levels frees tables no snapshot holds; vector indexes copied per level |
| `methods` | method registry (area, name, note), `MINIDB_<AREA>` defaults, `minidb_methods` rows |
| `threads` | `threads_max` (MINIDB_THREADS, else the cores this process may use; no fixed cap) and `threads_run` (jobs on new threads, job 0 on the caller): every thread pool asks it (ivf, vcache, vecscan, static models; the bert helper pool is sized by it) |
| `json`, `safetensors`, `model` | JSON tree reader (arena); safetensors header + mmap'd tensors, F32/F16/BF16 → f32; models folder (`MINIDB_MODELS`, else next to the exe, else `./models`), kind/dims/max_tokens from files, weights fingerprint, `minidb_models` |
| `unicode`, `unicode_data` | classes, full lowercase, canonical decomposition (tables generated by tools/gen_unicode.py) |
| `tokenizer` | tokenizer.json → WordPiece with BertNormalizer/BertPreTokenizer, post-processor specials |
| `fts_tokenize` | keyword search tokenizers (stage 8): kinds table `unicode61`, `trigram`; tokens with byte ranges via callback; tables in `fts_unicode_data.c` |
| `fts`, `fts_query`, `fts_match`, `fts_topk`, `fts_index`, `fts_build` | fts5 tables: `Table.fts` (CREATE VIRTUAL TABLE text, tokenizer, UNINDEXED flags; args parsed as SQLite's fts5_config); MATCH query strings → `FqNode` trees (fts_query.c, SQLite precedence, empty phrases drop out); `EX_MATCH` (bind: `t MATCH q`, `t = q`, `col MATCH q`) evaluated per row (fts_match.c) from the forward index (each row's tokens as term ids; rows not in the table, e.g. join copies, are tokenized) on the candidate rows of the posting index (`fts_index`: term → ascending row positions; rows known by slots (fts_index_int.h) and pinned by refs, kept up to date row by row: fts_build.c; `scan_narrow` → `narrow_by_match`); `ORDER BY rank LIMIT k`: fts_topk.c (candidates by score; one word: a pass over count bytes and row lengths); `EX_FTS_AUX` = `bm25()`, hidden `rank`, `highlight()`: bound to `Source.match` (the source's MATCH cache, set when the MATCH binds), scored per row from SQLite-style phrase hits (AND/OR/NOT/NEAR poslist rules) + an IDF pass per query |
| `fts_file`, `fts_cold` | the keyword index in the file (postings and places as varints, row lengths, rowids) and searches with it in tables that were not read: a posting index that loads the query's words, with the whole table's statistics |
| `embed`, `bert`, `bert8`, `bert_ops`, `bert_pool`, `amx`, `amx8`, `amx_attention`, `neon` | area `embed`: models loaded on first use and kept (tokenizer.json parsed on its own thread while the weights load; static rows read in place from the mapping); static = mean of rows; transformer = BERT encoder (bert_amx8: bert8.c on 8-bit AMX tiles, amx8.c, attention in amx_attention.c; bert_amx: bf16 tiles, amx.c; bert_f32: blocked AVX2 matmul; helper threads, bert_pool.c, spin 100 µs, then sleep: parts of a short text's products, rows of a longer one, or whole texts of a batch; the caller waits only for helpers inside a job). Recent results per model (two generations of 512 texts) answer repeated texts. `cons_embed_prefetch` (constraint.c) embeds the texts of all rows of an INSERT/UPDATE at once into a per-statement cache (`embed_prefetch`) that `embed()` reads |
| `filelock`, `pager` (`pager_write`: free pages, commits), `btree`, `codec` | file storage (docs/STORAGE.md): locks between processes on bytes past the file's end; COW pages with their birth generation, free pages with the generation that freed them, meta pages (one fdatasync per commit: the meta lists the pages written with checksums, checked by the first opener), reads through a shared mapping, pinned generations; B+tree by rowid with births and row counts in its interior entries; byte encoding |
| `store`, `store_load`, `store_write`, `store_check`, `catrec` | tables ↔ file: `store_begin` before each statement (newest generation, or the transaction's; write lock, `database_busy`, `write_conflict`), branch list and catalog brought up to it (tables found again by `Table.uid`), `db_table` reads a table's rows when first used and only rewritten leaves after other processes' commits (rows that did not change keep their `Row`), `store_point`: one row of a cold table; `store_write`: commits write the rows named in `Table.log` of all changed branches as one generation; `store_reset` after a commit that could not be written; `PRAGMA integrity_check`; catalog records |
| `cold`, `cold_join`, `cold_stream`, `cold_write` | a large table that was not read yet (docs/STORAGE.md "Without reading a table whole"): a stand-in table gets only the rows a query or a change can need (rowid terms, stored indexes, LIMIT, joins by rowid, also through ORs over LEFT JOINs), or its rows pass through once in blocks |
| `blob`, `colidx_file`, `ivf_file`, `vec_cold` | column indexes and ivf lists stored in the file as immutable runs of pages; later changes are found by the births of the table's pages |
| `bigmem`, `rowmem` | memory limit (`MINIDB_MEMORY`, else half of the machine's or cgroup's): beyond it rows and cache arrays live in an unlinked, mapped temporary file |
| `rows`, `cacheset` | versions of a table: `table_clone` shares the row array in O(1) (appends go in place behind what others see, other changes copy the pointers), and the cache set (int8 copies, column copies, keyword index, ivf data), which a statement holds at one version (`cache_use` … `cache_end`) |
| `hub`, `hub_commit`, `server` | `./minidb serve`: a thread and a `Db` per connection; the hub has the committed state (immutable table versions) readers take and the head the next writer starts from, one writer at a time, group commit, `minidb_sessions`; the server accepts connections (Unix socket, TCP with a token) and runs `requests` on each |
| `output` | builds one JSON line per statement in a buffer; db_execute commits, then prints it with out_flush (durability: a printed line is committed) |
| `value` | `Value` type, text↔number (`parse_double`: exact 128-bit decimal → double for ≤ 19 digits and \|exp\| ≤ 19, strtod otherwise), comparison order, real formatting (SQLite 3.52+: 15 digits if they read back, else 17) |
| `error` | `DbError {code, message, hint, off}`; `off` → line/column; `NameHint` ("did you mean …?" + valid names) |
| `arena`, `strbuf`, `hashmap`, `util` (Vec, `sort_with`, `file_sync`) | foundations, unit-tested in `unittests/` |

## Memory

- Statement arena (`Db`): AST, temporary values and strings, dropped by
  `arena_reset` at statement end. `Value` never owns bytes. Every change
  of `Table.rows` calls `table_touch` (bumps `Table.version`: column
  indexes and the rowid-order cache become stale); appends call
  `table_touch_grown`, so caches read at a version since `grow_from` skip
  the rows they had (`table_grown_since`: column copies, vcache, ivf). Rows stay in rowid
  order between statements (`table_mark_unsorted` → sorted at statement
  end), as SQLite scans; GROUP BY groups are emitted in key order.
- Long-lived objects (Db, catalog, tables, indexes, models): malloc/free,
  owner named in each header; the fts index holds Row.refs on its rows.
- Threads (server only): a committed table is never changed; what is built
  lazily on it (column indexes, caches, rows read from the file) is guarded
  by its cache set's build lock and published with release stores; state of
  a statement is `_Thread_local` or in the `Db`; counts are atomic when
  `rows_threaded`. `./build.sh threads` + tools/probe_server.py find races.

## Areas and methods (SPEC "Alternatives")

Each area: one small interface, a method registry (methods.c),
`MINIDB_<AREA>` selection, listed by `minidb_methods`.

- `vector_index`: `ivf_est` (default) / `ivf` / `ivf_probe` / `flat`; the
  first three share lists, building and upkeep.
- `vector_scan`: `clusters` (default) / `sq8` (int8 copy, rigorous bounds,
  a 4-bit copy read first on VNNI processors) / `f32`.
- `filter_scan`: `columns` (colcache.c) / `rows`. `distance`:
  `DistanceMethod` (distance.h; f32 blocks summed in f64 by default).
- `embed`: `bert_amx8` (default with AMX) / `bert_amx` / `bert_f32` /
  `_1thread` / `_erff`.
- `text_index`: `postings` (fts_index.c: term → rows with counts, adjacent
  pairs → rows with counts, forward index; bags of words and two-word
  phrases are scored from the counts alone; default) / `scan`.
- `neon.c`: the kernels of most areas for ARM64, checked on a C model of
  the intrinsics (tools/arm64.sh).

## Design notes by topic

- **Vectors**: f32 inside each Row block; scans read the int8 copy
  (vcache.c) and re-rank exactly; caches of rows (vcache, ivf entries, FTS
  forward index) hold `Row.refs`, since a freed address can come back.
- **Storage**: `docs/STORAGE.md` (4 KB COW pages, checksummed meta pages,
  B+trees by rowid; a table's rows are read when first used, of a large one
  only those needed; every change of a stored row is noted with
  `table_log` for the commit).
- **Text models**: model = folder (tokenizer, network, pooling from its
  files); loaded on first use; generated columns keep model + fingerprint.

## Important decisions

- Queries: a compound is a wrapper Select (ORDER BY/LIMIT) over cores
  chained by `next`. All results flow through `RowSink` (output, INSERT,
  subquery values, temp tables). Subqueries run via `EvalCtx.subquery`;
  outer columns bind with `Expr.depth`; uncorrelated results are cached
  per statement. CTEs / FROM subqueries become temp tables (`db->temps`)
  with SQLite's expression affinity (`RowSink.aff`).
- Statements run as soon as read; errors carry a byte offset and a hint. Bind marks constant subtrees (`Expr.konst`); constant calls cache their
  result per statement (`Expr.cache`; text vector arguments in the
  argument's `cache_store`). `ORDER BY … LIMIT k`: k-row heap (ties by
  arrival), or an early stop when the scan is already in that order.
- Generated columns: `Column.gen_sql`, re-parsed per statement, in order.