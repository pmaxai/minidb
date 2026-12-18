# minidb architecture

C17, no libraries beyond libc/POSIX. One `.c`/`.h` pair per module in `src/`.
Build: `./build.sh` (fast), `./build.sh check` (ASan+UBSan), `./build.sh unit`.

## Pipeline

```
stdin → reader → lexer → parser (AST) → planner* → executor → output
                                              ↓
                                   catalog / storage* / indexes*
```
(* = not written yet; the executor binds and runs the AST directly)

| Module | Job |
|---|---|
| `main.c` | command line, loop over statements |
| `reader` | splits input into statements as soon as a `;` arrives (respects strings, quoted names, comments); tracks line/column of each statement |
| `lexer` | tokens with byte offsets; keywords are bare identifiers matched case-insensitively by the parser |
| `parser` / `parse_expr` / `parse_int.h` | statements (parser.c) and Pratt expression parser with SQLite precedence (parse_expr.c) → `ast.h`; depth limit → `too_complex` |
| `eval` | expression → `Value`; operators with SQLite NULL/overflow/numeric rules; comparison affinity |
| `functions` | scalar function table (name, arg counts, C function), incl. vector functions |
| `aggregate` | count/sum/total/avg/min/max/group_concat state machines |
| `catalog` | in-memory tables (rows = one malloc block each), affinity rules, CAST |
| `vector` | JSON ↔ vector, scalar f64 reference distances |
| `textutil` | UTF-8 decode/length/offset, LIKE and GLOB matchers |
| `exec` | owns `Db`; runs statements (CREATE/DROP TABLE, INSERT) and dispatches the rest; `exec_int.h` is the executor-internal header |
| `bind` | name binding against a `SourceList`: column refs → column index (one table) or wide-row offset (joins), `t.col`, rowid names, ambiguity, result aliases in WHERE/GROUP BY/HAVING |
| `scan` | FROM list: opens sources (tables, CTEs, FROM subqueries, table functions, system tables) as tables, USING → ON, nested-loop join iterator (`Scan`, INNER/LEFT/CROSS); CTE materialization incl. WITH RECURSIVE |
| `select` | SELECT pipeline (results go to a `RowSink`: output, INSERT buffer, later subqueries): scan → WHERE → [group] → project → [distinct] → [sort] → offset/limit (Collector, merge sort, GROUP BY) |
| `compound` | UNION [ALL]/INTERSECT/EXCEPT over cores chained by `Select.next`; ORDER BY/LIMIT on the wrapper |
| `tablefunc` | table functions in FROM (`read_vectors`) → temporary Table |
| `vindex` | CREATE/DROP VECTOR INDEX, `VecIndex` objects |
| `constraint` | DEFAULT/NOT NULL/CHECK/PRIMARY KEY/UNIQUE, INTEGER PRIMARY KEY = rowid (`Table.ipk`); constraint texts stored in the Table and re-parsed once per statement (`Cons`); `cons_check` checks all new rows of INSERT/UPDATE/ADD COLUMN before anything is stored (OR IGNORE/REPLACE); 16+ new rows → statement-scope key hash instead of a scan per row; keys tried in SQLite's order (rowid, newest key first) |
| `index` | CREATE [UNIQUE] INDEX / DROP INDEX: unique index = enforced key in `Table.keys`, plain index recorded in `Table.indexes` (not used by queries yet) |
| `alter`, `alter_col` | ALTER TABLE ADD COLUMN / RENAME TO; RENAME COLUMN / DROP COLUMN (CHECK texts rewritten via the lexer) |
| `txn` | BEGIN/COMMIT/ROLLBACK in memory: catalog snapshot at BEGIN, a table is copied (rows shared, `Row.refs`) before its first change in the transaction (`table_for_write`); vector indexes copied at BEGIN |
| `methods` | method registry (area, name, note), `MINIDB_<AREA>` defaults, `minidb_methods` rows |
| `pager`, `btree`, `codec` | file storage (docs/STORAGE.md): COW pages + meta pages, B+tree by rowid, byte encoding |
| `store` | tables ↔ file: loads all tables at open; commit (after each autocommit statement and COMMIT) rewrites dirty tables' trees + the catalog record (rowid 1 of the catalog tree; includes vector index defs) |
| `output` | builds one JSON line per statement in a buffer; db_execute commits, then prints it with out_flush (durability: a printed line is committed) |
| `value` | `Value` type, text↔number, comparison order, real formatting (shortest round-trip, SQLite style) |
| `error` | `DbError {code, message, hint, off}`; `off` → line/column via `text_position` |
| `arena`, `strbuf`, `hashmap`, `util` (Vec) | foundations, unit-tested in `unittests/` |

## Memory

- Each statement gets the `Db` statement arena; AST, temporary values and
  strings live there and are dropped by `arena_reset` at statement end.
- `Value` never owns bytes. Anything stored in a table must be copied out of
  the statement arena into table-owned memory.
- Long-lived objects (Db, catalog, tables, indexes, models) use malloc/free
  with an explicit owner named in each header.

## Areas and methods (SPEC "Alternatives")

Each area gets one small interface struct of function pointers, a method
registry, and `MINIDB_<AREA>` env selection; `minidb_methods` lists them.
Planned areas: `distance` (scalar, avx2, …), `vector_index` (flat, ivf,
hnsw, …), `vector_store`, `embed` (model compute), `text_index` (fts),
`executor`, `storage`.

Registry (`methods[]`, `default_method`, `method_find`) in methods.c;
areas get interface structs as their second method arrives.
`vector_index`: only `flat` (keeps no data; searches are exact scans and
the planner does not use indexes yet). `distance`: only `scalar_f64`
(vector.c), not switchable yet.

## Plans that shape the design now

- **Vectors** are stored outside the row data, per (table, column), in one
  contiguous 64-byte-aligned float32 block (row i → slot), so exact search is
  a tight SIMD loop over memory and can be memory-mapped from the file. Rows
  keep a slot number. Search keeps a top-k heap; threads split the block.
- **Storage (stage 6)**: see `docs/STORAGE.md` (4096-byte copy-on-write
  pages, two checksummed meta pages, B+trees keyed by rowid, tables loaded
  into memory at open). Commit diffs a dirty table (Table.dirty, set by
  table_for_write) against a snapshot of its committed Row pointers.
- **Text models (stage 7)**: model = folder; tokenizer, network and pooling
  are separate parts chosen from the model's files (WordPiece now, BPE and
  SentencePiece later). Weights memory-mapped; loaded on first use. Unicode
  tables generated by a script in `tools/`.
- **Nothing assumes ASCII text, English or a fixed vector size.** Text is
  UTF-8 bytes; `length()` counts code points; dims come from the column type
  or the model.

## Important decisions

- Queries: `parse_query` handles SELECT / VALUES / WITH; a compound is a
  wrapper Select (ORDER BY/LIMIT) over cores chained by `next`. All query
  results flow through `RowSink` (output, INSERT, subquery value lists,
  temp tables). Subqueries run via `EvalCtx.subquery`; outer columns bind
  with `Expr.depth` and read `ctx->parent` rows; uncorrelated results are
  cached per statement. CTEs and FROM subqueries are materialized into
  temp tables (`db->temps`, freed at statement end).
- Statements run as soon as they are read (`read(2)` on stdin, not stdio
  buffering), so crash tests see confirmed lines.
- Errors carry a byte offset into the statement text; the reader knows the
  statement's start position in the whole input.
- Column names: alias, else column name, else the expression's source text.
