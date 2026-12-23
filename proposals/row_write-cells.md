# Proposal: row_write cells
Status: in progress
Checked at: (to be filled in when the checks have run)
Switch: MINIDB_ROW_WRITE=cells (new; the default on this branch) | values (as on main); asks to become the default: yes

## Idea
How a commit turns changed rows into pages (store_write.c write_table,
btree.c apply_leaf). Method values, as on main: a row's values are
encoded into a batch buffer (enc_value: a reserve and a switch per
value) and a BtChange is pushed; at 32 MB the batch goes to bt_apply,
where every change gets a malloc'ed cell (make_cell: 14 bytes of header
and a copy of the values), the cells are copied into page buffers
(pack_leaves), those into the pager's buffer (pager_write), and every
cell is freed.

Method cells: a row that fits a leaf is encoded as the finished leaf
cell at once (one pass for its size, one reserve, header and values
written in place), and its BtChange says so (BtChange.cell): apply_leaf
takes the cell as it is. No allocation, no copy and no free per row.
Rows too long for a leaf (chains) go the old way. A batch ends by the
values' bytes as before (Writer.bytes), the changes come in the same
order, so every page gets the same number and the same bytes: the file
is the same byte for byte, which is the test (tools/row_write_same.py).

With it, for both methods: integers and lengths are written with one
store where the machine's byte order is the file's (codec.c put_u32,
put_u64: the byte loops stayed loops at -O2, 30 instructions of the 70 a
value cost), and enc_value writes through the same function as the
cells (enc_value_at), so there is one encoder.

Not built (see "Risks and open points"): the encoding on several
threads.

## Results (2026-12-23 01:54-02:12 UTC, one run; 2 cores, Intel(R) Xeon(R) Processor @ 2.30GHz; to be repeated with the committed tools when the checks have run)
Where the COMMIT of tests/bench.py's load_rows goes on main a00aa56 (1M
rows of 4 columns in one transaction, 52 MB file; timers around the
steps, three runs; the COMMIT is 0.25-0.28 s of load_rows' 0.49 s):

| step | ms |
|---|---|
| rows found and encoded (put_changes without bt_apply): 140 ns a row, about 500 instructions | 138-142 |
| bt_apply: a cell made for every change (malloc, copy) | 68-77 |
| bt_apply: cells packed into pages, without the pager | 16 |
| bt_apply: the rest (cells freed, interior nodes) | 20-25 |
| pager_write (copies) and flush_pending (pwritev) | 19 (of it 16 pwritev) |
| pager_commit (fdatasync and the root) | 20-26 |
| whole COMMIT | 297-303 |

Instructions of store_commit for that load (callgrind, portable build):
main 1167M -> cells 694M -> with the one-store integers 511M
(enc_value_at 281M -> 98M).

| Benchmark | values | cells |
|---|---|---|
| the load of load_rows from a file as standard input, scratch script, 9 runs each in turn, medians (best): whole | 0.489 s (0.471) | 0.398 s (0.390): x1.23 |
| ... its COMMIT | 0.243 s (0.234) | 0.156 s (0.153): x1.55 |
| the COMMIT with values before the one-store integers (7 runs) | 0.261 s (0.238) | |

## Tests (so far)
- tools/row_write_same.py (new): every test file and every script of
  unittests/sql on a database file with values, cells, values again, and
  random loads (rows from a few bytes to five pages, statements of 1 to
  20000 rows, updates, deletes, transactions): files and answers
  compared. Four runs with 16 different loads: 235 scripts, 0 differ
  (171-392 MB compared a run).
- On the way: one load's file differed in 1 run of 7. Not the method:
  with grouped commits (area commits, the default) a group ends after 2
  ms by the clock, and the same method writes another file now and then
  (values three times: 1 run of 40 differed). The tool therefore runs
  with MINIDB_COMMITS=single and MINIDB_STATEMENTS=serial: 60 runs of
  that load, 0 differ.
- tools/gate.sh with the method on and off: first run ok with values;
  with cells the full tests passed (6388/6388) and the gate stopped at
  the tool's difference described above. Running again.
- Not yet: checking build, clang, unit, arm64, test_all_methods, the
  crash and several-process probes, the fuzzer.

## Changes
- src/btree.h, src/btree.c: BtChange.cell, BT_CELL_HDR, BT_LOCAL_MAX,
  bt_cell_header; apply_leaf takes a finished cell.
- src/store_write.c: Writer.cells and Writer.bytes; writer_put encodes
  the cell.
- src/codec.c/.h: enc_value_size, enc_value_at; put_u32/put_u64 with one
  store on little-endian machines.
- src/blob.c: one initializer (the new field).
- src/methods.c: area row_write.
- tools: row_write_same.py (new), row_write_load.py (new: the load with
  the COMMIT timed apart, files compared), method_ab.py (new:
  tests/bench.py with two methods of any area in turn), gate.sh (the
  comparison added: 26 s).
Nothing in the file format (the files are the same), build.sh, tests/ or
the core types.

## Risks and open points
- The server commits through hub_commit.c: to check that it reaches
  write_table like the stdin session (then it gets cells too, on its
  one writing thread).
- Not built, the next step if wanted: the encoding on several threads.
  What is left of the COMMIT (0.156 s) is about 60 ms of finding and
  encoding rows, 41 ms of writing and syncing, the rest packing. Plan:
  pieces of the sorted change log taken from a shared counter, each
  thread encoding cells into buffers of its own; the main thread
  strings the pieces together in order and cuts the batches where they
  are cut now. To bound memory as now (32 MB and one row): a byte budget
  for all threads together, checked after every row; a piece cut short
  by it is finished by the main thread. On 2 cores about 30 ms of the
  load's 400.
- btree.c was changed on main on 2026-12-23 (lookups); the apply path
  was last changed on 2026-12-22 07:34.

## Log (newest first)
2026-12-23 02:12 UTC: tools/row_write_same.py written; the difference it
showed now and then traced to grouped commits (the clock), the tool
pinned to single commits; integers written with one store (both
methods); tools/row_write_load.py and tools/method_ab.py. Next step: the
gate on and off, the other builds and probes (list under "Tests"), the
numbers with the committed tools in one run, then status ready.

2026-12-23 01:57 UTC: first step built: BtChange.cell (apply_leaf takes
a finished cell as it is), enc_value_size and enc_value_at, writer_put
encodes cells on one thread when MINIDB_ROW_WRITE=cells; batches end by
the values' bytes as before. The load's file is the same byte for byte,
its COMMIT 0.261 -> 0.174 s.

2026-12-23 01:54 UTC: premise measured (above), plan written, nothing
built.
