# Proposal: row_write cells
Status: in progress
Checked at: (nothing built yet; branch made from main a00aa56)
Switch: MINIDB_ROW_WRITE=cells (new) | values (as now); asks to become the default: yes, if the numbers hold and the files stay the same byte for byte

## Idea
How a commit turns changed rows into pages (store_write.c write_table,
btree.c apply_leaf). Now, one row at a time on one thread: its values
are encoded into a batch buffer (enc_value: a reserve and a switch per
value), a BtChange is pushed; at 32 MB the batch goes to bt_apply, where
every change gets a malloc'ed cell (make_cell: 14 bytes of header and a
copy of the values), the cells are copied into page buffers
(pack_leaves), those into the pager's buffer (pager_write), and every
cell is freed.

Method cells: the rows of a batch are encoded as finished leaf cells
(header and values, one size pass and one reserve per row), by all
threads at once when many rows changed (pieces of the sorted change log
taken from a shared counter, each thread into buffers of its own; the
main thread strings the pieces together in order and cuts the batches
where the method values cuts them). A BtChange says that its data is a
finished cell, and apply_leaf takes it as it is: no malloc, no copy, no
free per row. Values too long for a leaf (chains) go the old way. Batch
ends, change order and so page numbers stay as they are: the file must
come out the same byte for byte, which is the test.

## Results (first numbers; 2026-12-23 01:54-02:05 UTC, 2 cores, Intel(R) Xeon(R) Processor @ 2.30GHz)
Where the COMMIT of tests/bench.py's load_rows goes (1M rows of 4
columns in one transaction, 52 MB file; main a00aa56 with timers around
the steps, three runs; the COMMIT is 0.25-0.28 s of load_rows' 0.49 s,
and more than half of it with the method ahead of area statements):

| step | ms |
|---|---|
| rows found and encoded (put_changes without bt_apply): 140 ns a row, about 500 instructions | 138-142 |
| bt_apply: a cell made for every change (malloc, copy) | 68-77 |
| bt_apply: cells packed into pages, without the pager | 16 |
| bt_apply: the rest (cells freed, interior nodes) | 20-25 |
| pager_write (copies) and flush_pending (pwritev) | 19 (of it 16 pwritev) |
| pager_commit (fdatasync and the root) | 20-26 |
| whole COMMIT | 297-303 |

Expected: the cells and their frees go (about 90 ms), the encoding gets
tighter and runs on all threads (140 -> 35-50 ms on 2 cores): COMMIT 0.30
-> about 0.13 s, load_rows 0.49 -> about 0.33 s (with ahead 0.41 ->
0.25).

| Benchmark | current default (values) | this method (cells), one thread so far |
|---|---|---|
| the COMMIT of the load (1M rows; scratch script, 7 runs each in turn, medians, best in brackets) | 0.261 s (0.238) | 0.174 s (0.149) |

The two database files of that load (52.7 MB) are the same byte for
byte; so are two files of the method values (a file does not depend on
the time or on addresses).

## Tests
None yet. Planned: a tool that runs every test file and unit SQL script
on a database file with both methods and compares the files byte for
byte (first: are two files of the same method equal at all?), also with
rows that need chains, deletes and updates in the log, several tables,
branches; the gate with the method on and off; the crash and
several-process probes (probe_crash_big.py, probe_procs.py,
probe_txn_big.py, probe_cold_write.py); the thread sanitizer.

## Changes
Planned: src/store_write.c (the writer), src/btree.c and btree.h
(BtChange.cell, apply_leaf), src/methods.c. Nothing in the file format,
build.sh, tests/ or the core types.

## Risks and open points
- Memory: the method values holds 32 MB of encoded rows at most (plus
  one row). Pieces encoded ahead by several threads must be bounded too:
  a byte budget for all threads together, checked after every row; a
  piece cut short by it is finished by the main thread in order.
- The server writes through hub_commit.c: which thread calls write_table
  there, and may it start threads (threads_max)? Small commits (some
  thousand rows) stay on one thread anyway.
- Rows are read by the encoding threads while nothing changes them: true
  during a commit of the stdin session; to check for the server (a
  writer builds on the newest state while readers read).
- btree.c was changed on main on 2026-12-23 (lookups); the apply path
  was last changed on 2026-12-22 07:34.

## Log (newest first)
2026-12-23 02:05 UTC: first step built: BtChange.cell (apply_leaf takes
a finished cell as it is), enc_value_size and enc_value_at (codec.c;
enc_value now calls enc_value_at, one encoder for both methods),
writer_put encodes cells on one thread when MINIDB_ROW_WRITE=cells (the
default on this branch); batches end by the values' bytes as before
(Writer.bytes). The load's file is the same byte for byte, its COMMIT
0.261 -> 0.174 s. Not run yet: any test. Next step:
tools/row_write_same.py (every test file and unit script on a file with
both methods, files compared), the gate on and off, then the encoding on
several threads (plan under "Idea"; the risks under "Risks").

2026-12-23 01:54 UTC: premise measured (above), plan written, nothing
built.
