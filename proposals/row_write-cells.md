# Proposal: row_write cells
Status: ready
Checked at: ca41742 (merged with main at f05bcef)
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

## Results (2026-12-23 01:54-02:36 UTC, one run; 2 cores, Intel(R) Xeon(R) Processor @ 2.30GHz, AVX-512 + AMX; full sizes)
The machine is noisy: every comparison takes the two methods in turn;
medians, best times in brackets. Measured at b08512a (main a00aa56,
where statements ahead was not merged yet); at the
commit named above (statements ahead merged and the default), 9 runs
each with tools/row_write_load.py: load 0.463 (0.409) -> 0.388 s
(0.338), x1.19; its COMMIT 0.266 (0.223) -> 0.186 s (0.147), x1.43.

| Benchmark | values | cells |
|---|---|---|
| load_rows, tests/bench.py, 10 runs each | 0.484 s (0.453) | 0.397 s (0.378): x1.22 |
| load_rows in the whole benchmark, 4 runs each | 0.480 s (0.447) | 0.410 s (0.370): x1.17 |
| the same load, tools/row_write_load.py, 9 runs each: whole | 0.479 s (0.437) | 0.408 s (0.371): x1.18 |
| ... before the COMMIT's answer | 0.245 s | 0.245 s |
| ... the COMMIT | 0.235 s (0.203) | 0.160 s (0.140): x1.47 |
| vec_index_insert, 10 runs each | 0.036 s (0.030) | 0.035 s (0.031) |
| embed_docs_potion, 10 runs each | 0.026 s (0.022) | 0.024 s (0.022) |
| single_inserts, 10 runs each | 0.025 s (0.023) | 0.025 s (0.024) |

The other lines of the whole benchmark (41, 4 runs each in turn): between
x0.70 and x1.37 with no pattern; none of them commits many rows inside
the measured part.

The method values itself got faster on this branch by the one-store
integers (its COMMIT of this load on main: 0.26 s, 7 runs), so against
main the COMMIT is 0.26 -> 0.16 s.

Commands to repeat them:
`python3 tools/method_ab.py row_write values cells -n 10 --only load_rows,single_inserts,embed_docs_potion,vec_index_insert`,
`python3 tools/method_ab.py row_write values cells -n 4`,
`python3 tools/row_write_load.py -n 9` (also compares the two files).

Where the COMMIT of load_rows goes on main a00aa56 (1M rows of 4 columns
in one transaction, 52 MB file; timers around the steps, three runs):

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

## Tests
On 2 cores, gcc 13.3 unless said. At the commit named above: the gate
on and off, clang, test_all_methods, the load; everything else at
b08512a (main a00aa56; the merge of main since touched none of this
branch's source files but methods.c, one line next to mine).
- tools/gate.sh (full tests 6388/6388, statements_diff, row_write_same,
  statements_ahead, checking build, sql_regress, quick checking run
  1820/1820): ok with the method on (default) and off
  (MINIDB_ROW_WRITE=values).
- tools/row_write_same.py (new): every test file and every script of
  unittests/sql on a database file with values, cells, values again, and
  random loads (rows from a few bytes to five pages, statements of 1 to
  20000 rows, updates, deletes, transactions): files and answers
  compared. Fast build, four runs with 16 different loads: 235 scripts,
  0 differ (171-392 MB compared a run). Checking build: 234 scripts, 0
  differ. clang and portable builds: 3 loads each, 0 differ.
- A difference on the way that was not the method's: one load's file
  differed in 1 run of 7. With grouped commits (area commits, the
  default) a group ends after 2 ms by the clock, and the same method
  writes another file now and then (values three times: 1 run of 40
  differed). The tool therefore runs with MINIDB_COMMITS=single and
  MINIDB_STATEMENTS=serial: 60 runs of that load, 0 differ.
- tools/test_all_methods.sh: 29 ok. ./build.sh unit: all ok.
  tools/arm64.sh: 1820/1820. CC=clang ./build.sh (clang 18.1) and
  ./build.sh portable: build, quick tests 1820/1820. gcc-12 is not
  installed here: not checked.
- Storage probes with cells: probe_crash_big.py (12 kill rounds with
  large commits, 0 problems; also with the checking build),
  probe_crash_branch.py (12 rounds, 0 problems), probe_txn_big.py (400
  queries, 0 differ), probe_procs.py ok, probe_cold_write.py (2137
  statements, 0 differ), probe_cold.py (2725, 0 differ),
  probe_branch_file.py (50 cases, 0 differ), probe_disk_full.py ok,
  probe_commit_groups.py (100 rounds, 0 problems).
- Fuzzer (tools/fuzz.py 200, checking build): 3919 runs of about 40
  statements, 0 problem inputs.
- The server commits through the same writer (hub_commit.c calls
  store_write): its tests are in the gate's runs (stage 16).
- No thread sanitizer run: the method starts no thread and shares
  nothing new.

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
- A cell made by the writer must be exactly what make_cell would make:
  both write the header through the same two helpers' layout
  (bt_cell_header: rowid, length, length again as the local length),
  and the comparison of whole files is the check.
- The one-store integers change the method values too (same bytes,
  fewer instructions). Big-endian machines keep the byte loops.
- Not built, the next step if wanted: the encoding on several threads.
  What is left of the COMMIT (0.16 s) is about 60 ms of finding and
  encoding rows, 41 ms of writing and syncing, the rest packing and
  copying pages. Plan: pieces of the sorted change log taken from a
  shared counter, each thread encoding cells into buffers of its own;
  the main thread strings the pieces together in order and cuts the
  batches where they are cut now (so the file stays the same). To bound
  memory as now (32 MB and one row): a byte budget for all threads
  together, checked after every row; a piece cut short by it is
  finished by the main thread. About 30 ms of the load's 390 on 2
  cores, 50 on 8.
- Also left: pack_leaves copies every page into a buffer that
  pager_write copies again (52 MB twice for this load).

## Log (newest first)
2026-12-23 02:45 UTC: all checks run (list under "Tests"), numbers taken
with the committed tools, main merged (f05bcef; two conflicts where main
had merged statements ahead next to this branch's lines in gate.sh and
methods.c, both sides kept), gate on and off again at the merge, status
ready. Nothing open on my side; the several-thread encoding is described
under "Risks and open points" and not begun.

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
