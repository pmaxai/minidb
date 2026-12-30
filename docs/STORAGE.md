# Storage (stages 6, 10, 14, 15)

One file `PATH`, no extra files. Page-based, copy-on-write, shared by any
number of processes. A committed line is durable; the file opens
correctly after `kill -9` or a power loss at any moment.

Modules: `filelock` (locks between processes) → `pager` (pages, commits,
free pages, reader pins) → `btree` (row trees) → `store` (branch list,
catalogs, statements, commits), `store_load` (rows into memory),
`store_check` (`PRAGMA integrity_check`), `catrec` (catalog records),
`codec` (values as bytes).

## File format 2

- Pages of 4096 bytes. Pages 0 and 1 are the two meta pages; generation g
  is written to page g & 1. Every other page starts with a 16-byte header:
  type, count, aux, and `gen`, the generation of the commit that wrote it
  (its **birth**). Pages a committed generation reaches are never
  overwritten while a reader or a crash may need them.
- **Meta page:** magic, version, generation, page count, the root record
  (inline up to 1200 bytes, else a chain of pages), the free pages, and
  the pages this commit wrote with checksums; a checksum of it all.
- **Root record** (`store.c enc_root`) = the branch list: next identity,
  then per branch name, parent, identity (`uid`, never reused), fork
  generation, and its catalog record (first page, birth, length).
- **Catalog record** (`catrec.c`) of a branch: a directory (per table uid,
  root page, its birth, rows, last rowid, definition length; per stored
  index its tree, its table and the generation it describes), the table
  definitions, the vector index definitions. A plain chain of pages.
- **Index data** (`blob.c`): bytes cut into pieces that fill a leaf, in a
  tree of their own keyed by piece number.
- **Row trees:** B+tree by rowid. A leaf holds cells (rowid, value
  bytes); values over ~4 KB go to a chain. An interior entry is (child,
  rows below, largest rowid, child's birth), so a reader sees what changed
  and how many rows are where without reading the children.
- **Free pages:** each with the generation that freed it: inline in the
  meta page, the rest in chunk pages of up to 250 (a stack). A page freed
  by commit f is still read by readers of generations before f, and by a
  fallback to generation f − 1; it is reused when neither is possible.

Nothing is walked at open. `PRAGMA integrity_check` checks that every page
is either reachable or free, exactly once.

## Commits

A commit takes the free pages from the newest meta page, writes its pages
(kept in a 4 MB buffer, then written in page order with `pwritev`), then
its meta page, then one `fdatasync`. Data and meta may reach the disk in
any order: the first process to open the file after everybody was gone
checks the pages the newest meta page lists, and if one differs, that
commit never finished (its line was not printed): the meta page is
cleared, the older one is the image. A commit whose pages do not fit the
list, or whose predecessor was made by another process (which may have
died between writing and syncing), syncs its data before the meta page.
If the last sync fails, the meta page is cleared again.

**Statements that wait together** (`commits.c`, area `commits`): when the
input already holds another `INSERT`, `UPDATE` or `DELETE`, a short change
outside a transaction leaves its commit to a later one: the write lock and
the view stay, the changes stay noted in the tables' logs, the answer is
held back (`Db.group`). The group is written as one generation when no such
statement follows, 2 ms after its first one (100 ms while fewer than 32
answers are held back, method `wide`), or when a statement took over 20 ms
(method `grouped`: 1 ms); then the lock is given back, and only then the answers are printed
(their reader may be waiting for another process). If the write fails, all
of the group's changes are gone and their answers say so. Changes through
stand-ins (`cold_write.c`) commit by themselves; while others wait, such a
table is read whole sooner.

## Several processes (stage 15)

Locks are POSIX record locks on bytes from 2^61 on (`filelock.h`): they
need no file and vanish with their process.

- byte 0, "open": shared by everybody; exclusive for the first opener
  while it creates or repairs the file.
- byte 1, the **write lock**: held from a transaction's first writing
  statement to its end. Waiting is polling (20 µs … 1 ms) up to
  `MINIDB_BUSY_TIMEOUT` ms, then `database_busy`.
- byte 2, shared: "somebody waits for the write lock".
- byte 3, exclusive: "the write lock is only held to store an index, after
  the statement was answered"; others wait for it whatever their timeout.
- byte 2^20 + g, shared: "this process reads generation g" (a **pin**).
  A commit asks for the oldest one (`F_GETLK`) and reuses only pages freed
  up to it. A reader pins, then checks that g is still the newest; if not,
  it starts again.

A session works on a `PagerView` (generation, page count, root record).
`store_begin` before each statement: outside a transaction it moves to the
newest generation (two loads from the mapped meta pages tell whether there
is one); in a transaction the first statement fixes the view and keeps it
pinned. A write in a transaction whose view is no longer the newest gets
`write_conflict`. When every table in use is in memory and nothing newer
is committed, nothing is locked at all. A pin outside a transaction is
kept between statements that arrive together and let go before waiting for
input (`store_idle`).

**Identity.** `Table.uid` names a table for ever, also across RENAME;
tables of branches made from each other share it. `Table.def_hash` tells
whether a definition changed.

## Rows in memory

The executor works on rows in memory (`Table.rows`). A table's rows are
read when a statement first uses it (`db_table` → `store_ready`; until
then `Table.cold`); lookups by rowid on a cold table read one row
(`store_point`). `Table.mem_gen` is the generation the rows are from.
After other processes committed, `store_read_rows` walks the new tree:
since trees only change by copying, a subtree born at or before `mem_gen`
is as it was, so only rewritten leaves are read, and a row that did not
change keeps its `Row` (caches of rows only see real changes). A table of
a branch starts from the rows of another branch's copy in memory: subtrees
that tree has at the same place are shared.

Statements note changed rowids in `Table.log`, numbered through all
versions of a table; `TableTree`, shared by the versions, is the tree in
the file and the number up to which it has the changes. A commit
(`store_write.c`) looks the later ones up and applies them to the tree, or
writes a new tree when more than a quarter of the rows changed. After a
commit that could not be written, `store_reset` drops the tables in memory.

### Without reading a table whole (`cold.c`)

A table of more than 4096 rows that was not read yet enters FROM as a
stand-in without rows. When the scan starts, the stand-in gets the rows
that can matter: by rowid terms (`=`, `IN`, ranges), the first or last ones
for a LIMIT in rowid order, by an index (terms on its first two items, be
they columns or expressions, also of a partial index the query implies;
with `ORDER BY … LIMIT`, `min()` or `max()` along the index only its first
or last rows, more and more of them until enough pass the other terms:
`cold_index.c`; where the 8 bytes stored of a value leave
many entries alike, a binary search reads a few of their rows:
`cold_edge.c`), a vector search, a distance under a number (`cold_near.c`, if
the centroids say that no more than some percent of the rows are that near) or a `MATCH`,
each through the index stored in the file (`colidx_file.c`, `vec_cold.c`,
`fts_cold.c`), or in a join those that its conditions on this table alone
find, or that the other side's few rows name (few after the conditions on
that side and its joins with tables already there), by one or two columns (`cold_join.c`). A join with
`ORDER BY … LIMIT` by a column of one table begins with the first rows of that table in this order
(`lead.c`), looks up the others for them, and takes eight times as many while too few come
through; so do one with a LIMIT alone, by the rowids of the table that SQLite's loops begin with, and `GROUP BY` its rowid with `ORDER BY … LIMIT` by its columns, and one table
alone, if WHERE has subqueries to run for its rows or groups are wanted in an index's order. Rows changed since the index was stored only count if they do not lie behind the part of the
index that was read. count(*) of the rows an index names exactly needs no row (`cold_counted`), and
if no row changed since and the query reads nothing but the index's first two
columns and the rowid, the rows are made of its entries (`cold_from_entries`). Where equal rows make no difference
(DISTINCT, GROUP BY and `count(DISTINCT …)` of one column, `x IN (SELECT c FROM t)`, EXISTS) the entries tell each value
once, and how many rows have it (`count(*) … GROUP BY c`); for few `x`, whether it is there at all (`cold_cover.c`).
An OR of terms names rows, too, if each of them needs
a row of a joined table, as `kw.id IS NOT NULL OR mv.id IS NOT NULL` with
`LEFT JOIN kw ON kw.id = t.id`: the union of what each names, which is how
the stage 8 hybrid search reads 60 rows of its table. Phrases are found
with the places of their words in the stored index, pair by pair, as the
pair index in memory does. A query that needs all rows once gets them in blocks that
are not kept, texts read in place in the mapping, a large table's by several threads that
read ahead of the query (`blocks.c`). Rows that WHERE's comparisons of a column with a constant, the sides of an `OR` of such or
the values of a list turn away leave no copy (`cold_stream.c`). If it reads nothing but
the first two columns of an index and has no `LIMIT`, they are made from the
index's data (`cold_cover.c`; what subqueries read of the row counts, too),
and so are many rows that a join looks up by their rowids. The hits of a
frequent word get rows of their own only where they join those of the other
tables, if the conditions on these leave fewer. A subquery that runs for each
row of the query around it fills its stand-in anew each time and lets the
rows go after the run (`cold_release`; its results are copied first). But where the rows around
are known, few of a table by their rowids, an index or a pass that keeps those that pass the other conditions,
the subquery's rows for all their keys are read at once, also those of a second table that joins the
first, and stay until the statement ends as the tables it reads (`coldhold.c`). Of a pass for `ORDER BY column DESC LIMIT k` the last rows are looked at first:
their k best are a bound for all others; if these do not pass the conditions (the page before a
date), those around the best of some rows from everywhere (`cut_by_last`). When this has cost about
as much as reading the table (`cold_charge`; a pass that reads less than half of the columns counts half), or the query needs more
(joins on other columns, windows), the table is read into memory as above,
from 32,000 rows on by several threads, each a part of the tree
(`store_load.c`); a join that leaves the vectors of a table alone gets the
other columns only, as a stand-in with all rows. A grouped join of a large table with others that have
one row at most for each of its rows, or that ask only for totals of its rows by their key, lets it pass by once, too: its groups are made as those of
one table with lookups in the others (`starjoin.c` `star_in_file`; also all rows of such a join), or before the join (`joingroups.c`). The first few searches after
that scan the vectors: the index's data and what goes with it take as long to
load as about five of them (`vindex_first_scan`).
In the server the session that does it also makes the vector and keyword
indexes in memory if searches used those in the file; until it is done
(`Table.preparing`) the others go on with stand-ins.

### Changing a table that was not read (`cold_write.c`)

An INSERT, UPDATE or DELETE on such a table works on a stand-in too, which
takes the table's place in the catalog for the statement. It gets the rows
WHERE can keep; an UPDATE of a column that a key or a unique index reads
then gets those that its new values could collide with
(`cold_update_rows`). For an INSERT it gets those that could collide: with rowids given that are not above the largest one,
or by unique keys and unique indexes of all kinds through their stored
index, and the last rows (the next rowid follows them). The commit
applies the change log to the tree as ever, then the table comes back with
the new root, still not read. `DELETE` without WHERE needs no rows at all.
Subqueries, `UPDATE … FROM` (whose join runs first and names the rows) and
`INSERT … SELECT` read the table as it was (`cold_write_source`), since they
are done before the first row changes; a SET whose subquery reads the table
that changes and OR FAIL / OR ROLLBACK read it whole. In a WITHOUT ROWID table
the rows lie in the order of the key: a new one's place is found by a binary
search in the tree, and the rows before and behind it tell its label
(`cold_neighbours`); an UPDATE of the key, or no label left between two rows,
reads the table.
In a transaction the stand-in stays after its statement (`cold_txn.c`): the
table is cold, but has the rows changed so far, whose rowids its change log
names (`Table.part`). The next write at the same level of savepoints adds
the rows it needs from the file, but for the logged ones; a query of this
table alone gets the rows WHERE names from the file and all changed ones;
anything else that reads it has the rest of the rows added first
(`store_ready`). After COMMIT it is a cold table again.
A statement that is several inside runs in a savepoint, and has one such
stand-in after the other: an upsert (the rows that its new ones may meet), the
commands of a keyword table, what foreign keys want done to other tables
(`fkey_act.c` finds the children by their index), and, on a table with
triggers, each row and each statement of a trigger (`trigger_rows.c`). Each
counts as 500 rows read (`cold_charge`), so a statement that changes many rows
one by one reads the table first.
Where no index knows WHERE's rows, a scan of the file finds their rowids
first, without keeping a row; if they are many, the table is read.

`RENAME`, `DROP INDEX`, `CREATE TRIGGER` and `ADD COLUMN` (but generated or
with a CHECK) change the definition alone: a table that was not read stays so
(`table_for_def`), and its rows stay as they are in the file. A value that is
missing at a row's end is NULL, or what the column's DEFAULT gave when it was
added (`Column.fill`, in the definition; every reader of stored rows takes it
from `stored_value`, `catrec.h`). The catalog record of a branch with such a
column has format 5 instead of 4: programs from before 2026-12-27 refuse it.

### Indexes in the file

An index on a large table (a vector index `ivf`, a column index or
unique key as prefixes of its first two columns with rowids, an index on
expressions, with a collation or a WHERE in the same way with the values
of its items, `VALUES_SEQ`, the keyword index of an fts5 table:
`ivf_file.h`, `colidx_file.h`, `fts_file.h`) is stored once its data is in memory and up to date, and again when more than an eighth of the
rows changed. That can take a while, so the statement or commit that made
it only notes that it is to be done (`Db.index_built`); it happens when no
input comes for 0.1 s, or at the end of the run (`db_idle`, `db_done`), if
nobody else writes; input that comes meanwhile ends it within a
millisecond or so (`blob_ask`), and it is tried again later. In the server the commit does it. The stored data is
never changed. What changed in the table since then is not recorded
anywhere either: pages born after the index's generation tell
(`store_changed_rows`), and their rows are tested one by one, or placed
into the lists anew when the index is taken into memory. A writer that
does not have the index in memory thus need not know about it.
All rows of a changed page count, so a few hundred changes all over a
large table make its indexes old long before an eighth of it has changed.
A lookup in a process of its own that finds more than `store_index_age`
rows to look at (or more than are worth a lookup each, `bt_worth`) reads
the table whole and has the index made (`store_index_old`, `cold_make_index`);
`store_save_indexes` then writes all indexes in memory that are half as old.

When a table is read whole, its column indexes come with it
(`colidx_load.c`): the stored rowids as positions, the rows that changed
since sorted into them, a few milliseconds instead of sorting every row
again.

A keyword search needs more than the rows it finds: bm25 counts rows and
words of the whole table. So the stand-in gets a posting index of its own
(`FtsIndex.cold`), which has the words of the query with their rows and
places from the file, without the rows that are gone since and with those
that came (tokenized), and the numbers of the whole table. Everything else
works on it as on an index in memory; only the rows of the answer are
read. The first `MATCH` of a process that reads the table after all, and
int8 copies, are still made in memory.

## The server (stage 16, `hub.c`, `hub_commit.c`)

Every connection has its own `Db`; the hub holds two states, lists of
immutable `Branch` objects: `durable` (= the newest generation in the file,
what readers take) and `head` (with commits that still wait for the disk,
what the next writer starts from). A writing statement outside a
transaction runs in an implicit one, so tables are copied (O(1),
`rows.c`) before they change. A commit puts its tables into `head`, lets the
next writer in, and writes `head` as one generation with one sync, if
nobody writes yet. A commit that comes meanwhile is confirmed later: the
session hands its answer to the hub and reads the next request, while the
hub's own thread writes everything that has come and sends the answers, as
long as there are any (`hub_answer`; a session does nothing more before its
answer is out: `hub_settle`). Statements within a transaction and answers
over 16 KB wait themselves. If writing fails, every commit since `durable`
fails (`Hub.epoch`), and the answers waiting become errors. The hub keeps the file's
write lock while commits follow each other, and gives it up when another
process waits for it (lock byte 2, "waiting"). `CREATE` / `DROP BRANCH` and
`PRAGMA integrity_check` first wait until everything is written.

## Branches (stage 10)

`CREATE BRANCH` adds an entry to the branch list that names the source's
catalog record: one meta page is written. Both branches note the fork
generation: pages born later belong to one branch alone; an older page is
freed only if no other branch's tree of the same table has it at that
place (`page_shared` → `bt_holds`: one descent per tree). `DROP BRANCH`
frees the branch's trees the same way, so no page is ever lost and no
sweep is needed.

## Not done yet

- The copies of columns are built in memory after opening, not stored, and
  a table read into memory gets its keyword index by tokenizing it.
- Changing rows reads the table first inside a transaction, in the server,
  with ON CONFLICT or subqueries in the statement, and if the rows cannot be
  found by rowid or a stored index.
