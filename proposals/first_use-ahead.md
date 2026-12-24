# Proposal: first_use ahead
Status: in progress
Checked at: -
Switch: MINIDB_FIRST_USE=ahead (new) | lazy (what main does); asks to become the default: yes

## Idea
Two things about a table are made by the first statement that needs them, and that
statement waits for them. Measured on main bd282b1 after the SQL benchmarks' load of
1,000,000 rows (in memory; one statement at a time, ms):

| First statement of its kind | first | again |
|---|---|---|
| `SELECT name FROM big WHERE id = …` | 9.5-10.7 | 0.2-0.35 |
| `SELECT grp % 50, count(*), sum(val), min(name) FROM big GROUP BY grp % 50` | 50-67 | 11-12 |

The lookup by rowid asks whether the rows are in rowid order and reads every row to find
out (colidx_rowid_ordered); the answer is carried from one version of a table to the
next, but a table that was only ever appended to never had one. The GROUP BY makes the
column copies (area filter_scan) of the three columns it reads, 20 bytes a row each.
The benchmark `group_by` is five such statements: 78-110 ms in the full run, 36-49 ms
for the same five once the copies are there. `pk_lookup` pays its 10 ms once in 230.

Method ahead:
1. An empty table is in rowid order, and rows appended with growing rowids keep it so
   (table_touch_ordered carries the answer already): the first row of a table sets it.
2. When no input has come for 100 ms after a session changed rows (where the indexes
   are written to the file already, db_idle), the column copies of the large tables in
   memory are made: number and text columns, at most 8 a table, on the waiting thread,
   a few blocks at a time with a look at the input between them, and not when memory is
   short (mem_full).

Approaches considered:
1. **Ahead in idle time (this).** Nobody waits, and a statement that comes meanwhile
   waits a millisecond at most.
2. **At the end of the load** (as tables with vectors do, colcache_loaded): the first
   query never waits, but the load does, 40-55 ms a million rows of three columns, and
   `load_rows` is timed.
3. **Unusual, not built: the copies written by the INSERT itself**, a value at a time
   as its row is made: no second pass over rows that have left the cache, but every
   INSERT pays for copies that may never be read.

## Results
None yet.

## Tests
None yet.

## Changes
Planned: `src/catalog.c` (the order of a table's first row), `src/colcopy.c` (copies
made in steps), `src/exec.c` (the idle step), `src/methods.c`.

## Risks and open points
- Copies nobody reads cost memory: 20 bytes a row and column.

## Log (newest first)
2026-12-25 00:05 UTC: branch from main bd282b1 after measuring the first statements of
the SQL benchmarks. Next: the two parts and their numbers.
