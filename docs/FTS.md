# Keyword search design (stage 8, FTS5-compatible)

Status (2026-12-19 05:10 UTC): built (a) tokenizers (`src/fts_tokenize.c`,
`tools/fts_tokdiff.py`), (b) fts5 tables (`src/fts.c`, also in files), (c)
MATCH: query parser `src/fts_query.c` (unittests/test_fts_query.c) and a
per-row evaluator `src/fts_match.c` without an index, (d) bm25/rank and
(e) highlight (fts_match.c), all checked by `tools/fts_matchdiff.py
[--bm25]` against SQLite, and (f) the posting index (`src/fts_index.c`,
method `text_index=postings`): `t MATCH const` reads only candidate rows,
bm25's n_p come from the postings; results identical to the `scan`
method. Next: top-k that skips rows which cannot reach the best k
(block-max / WAND), then compressed postings.

bm25/highlight hits follow SQLite's expression nodes: a phrase counts in a
row when its node sits on that row — AND that matches: both sides; AND
that does not match: nothing (poslists zeroed); OR: each side that
"stops" there (all its terms occur in the row); NOT: left side, and the
right side if it stops there (then it does not match). A phrase node
that stops without matching keeps, as fts5ExprNearTest leaves them, the
positions of the NEAR phrases before the first failing one; NEAR hits
are trimmed as fts5ExprNearIsMatch. Known differences (≈1 in 1000 random
queries): (1) a NOT whose left side matches no row at all is EOF from the
start, so SQLite never zeroes its right side, which then counts in the
right side's first row; (2) NEAR phrases after the failing one keep
positions from an earlier row in SQLite (we count none); (3) several
MATCH terms on one table are ANDed for bm25/rank/highlight as SQLite does
(`FtsMatchCache.and_prev`, `aux_query` in fts_match.c), except when
column (`col MATCH`) and table forms are mixed: then the last one counts.
Each later step should fit one run; check every step against Python's
`sqlite3` (it has FTS5) with a probe script in `tools/`.

## Steps

- (b) `CREATE VIRTUAL TABLE name USING fts5(col [UNINDEXED], …
  [, tokenize = '…'] [, prefix = '…'])`: a normal `Table` plus
  `Table.fts` (FtsInfo: tokenizer words, `FtsTokenizer *`, UNINDEXED
  flags, index). Columns have no type and no affinity (values kept as
  given). `SELECT *` shows only the declared columns; `rowid` works.
  Unknown tokenizer → `no_such_tokenizer`, hint = `fts_tokenizer_names()`.
  Touch: parser (CREATE VIRTUAL TABLE), exec_create_table, table
  free/clone (txn.c, branch.c), schema.c (`sql` = the original
  `CREATE VIRTUAL TABLE …` text), `--describe`, store.c (catalog record
  gets the fts words; until then refuse on files like branches did).
  `CREATE INDEX` on it and `ALTER TABLE … ADD COLUMN` → errors (as SQLite).
- (c) `WHERE name MATCH 'query'` (also `name = 'query'` and the
  table-valued form `name('query')`, done 2026-12-19 as a rewrite to
  `name MATCH 'query'` in scan.c): the table name binds as a
  hidden column. Query grammar (fts5.html "Full-text Query Syntax"):
  barewords / `"phrases"` (`""` escapes), `+` joins phrase parts, `*`
  prefix, `^` first token of a column, `NEAR(p1 p2, N)`, column filters
  `col:`, `{a b}:`, `-col:`, brackets; AND binds tighter than OR and
  NOT tighter than OR (checked with sqlite3; NOT vs AND unchecked), implicit
  AND between neighbours. Barewords `AND`, `OR`, `NOT`, `NEAR` are
  operators only in upper case. Errors → `syntax_error` with
  "expected …, found …" hints (SPEC: also for MATCH queries).
- Index: built lazily per `Table.version` (like column indexes) from the
  rows: term → postings (row position, column, token positions), plus
  per-row per-column token counts. Prefix queries scan a sorted term
  array. Later: incremental updates, compression, WAND (EXPERIMENTS).
- (d) `bm25(name [, w1, w2, …])` and the hidden `rank` column (= bm25
  with default weights; `ORDER BY rank` = best first). SQLite's formula
  (fts5_aux.c): for each phrase p, IDF = ln((N − n_p + 0.5) / (n_p + 0.5)),
  set to 1e-6 when ≤ 0 (N rows, n_p rows matching p); f = Σ over p's hits
  of the column weight; D = tokens in the row (all columns), avgdl =
  tokens / N; score = −Σ IDF·f·(k1+1) / (f + k1·(1 − b + b·D/avgdl)),
  k1 = 1.2, b = 0.75. Checked against sqlite3 on a 4-row table
  (2026-12-19, equal to all digits); verify more cases to 1e-9.
- (e) `highlight(name, col, open, close)`: the column text with each
  phrase hit wrapped, from the tokens' byte ranges; overlapping or
  adjacent hits merge into one span. `snippet` is not in SPEC.
- (f) Planner: `… WHERE name MATCH q ORDER BY rank LIMIT k` reads the
  postings, scores the matching rows only and keeps a top-k heap; this is
  what the hybrid query's inner `kw` CTE must hit (SPEC stage 8).
- (g) Files: the fts words in the catalog record; the index rebuilt at
  open (lazily) until it is worth storing.

## Notes

- Tokens: `fts_tokenize(t, text, len, ctx, fn)` calls `fn` with the
  folded token and its byte range; query phrases use the same tokenizer.
  A query token that tokenizes to nothing drops out of its phrase.
- trigram: a phrase of fewer than 3 characters matches nothing (SQLite
  then also allows LIKE/GLOB through the index; not in SPEC).
- Keep the area switchable: `text_index` methods (in-memory postings
  first), so compressed or block-max indexes can be added later.
