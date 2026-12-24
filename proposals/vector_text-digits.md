# Proposal: vector_text digits
Status: ready
Checked at: 0b661c1 (merged with main at 14e5dd2; the commits after it change only this file and a comment in `tools/vecfmt_all.sh`)
Switch: MINIDB_VECTOR_TEXT=digits (new) | printf (what main does); asks to become the default: yes (on this branch it is: first in `methods.c`)

## Idea
A vector's numbers are written with the C library: `{"vector": […]}` in a `--json` row
with one `snprintf("%.9g")` per number, and a vector as text (`vec_to_json`, a vector in
a text) with up to nine `snprintf` and nine `strtod` per number (the fewest digits that
read back). Measured on main (this machine): a statement
`SELECT embed('six words …', 'potion')` takes 44 us in the engine, of which the model
takes 1-2 and the 256 numbers of the answer about 30. The benchmarks `embed_query_*` are
such statements, and every query that returns vectors pays the same: 0.2 us a number in
a row, 3 us a number in a text.

Method digits (`src/vecfmt.c`): the digits of a 32-bit float by integer arithmetic. The
float is m · 2^e with m < 2^24, so its first nine decimal digits are `m · 10^p >> -e`
(or `m << e` over a power of ten) in 128 bits, with a remainder that says how to round.
From them:
- a row's number: the nine digits rounded as printf rounds (to the nearest, halves to
  even, on the exact number), written as `%.9g` writes them;
- a text's number: for p = 1 … 9 the p digits rounded the same way, until the decimal
  lies inside the float's rounding interval. That is the test "strtod, then to float,
  gives the float back", made on the integers. strtod rounds to a double first, which
  can decide otherwise for a decimal within 2^-29 of the interval's edge (not on it);
  a candidate within 2^-20 of the edge goes to printf's loop instead (1,772 of all
  floats).
The bytes are printf's. Numbers the 128 bits do not cover (below 1.1e-22, subnormal, not
finite) are written by printf as before.

Approaches considered:
1. **Exact digits in 128 bits (this).** The same bytes, 4 to 16 times faster.
2. **The shortest digits in rows too (Ryu, Schubfach).** About 8 digits a number instead
   of 9, so less for the client to read, but other bytes than now. Rows are compared by
   value, so the tests would pass; whoever keeps answers as text would see a change.
   Not built; it could follow as a third method on top of these integers
   (`vecfmt_short_digits` is that number already).
3. **Unusual: a row's vector in binary** (base64 of the floats). SPEC fixes the JSON
   form, so not possible.

## Results (2026-12-24 21:15 UTC, 2 cores, Intel Xeon 2.30 GHz with AVX-512 and AMX, KVM guest)
Main 14e5dd2 against this branch at 0b661c1, the programs in turn.

`python3 tools/embed_query_ab.py -n 21 main=MAIN/minidb digits=./minidb
printf=./minidb,MINIDB_VECTOR_TEXT=printf` (the timed part of `embed_query_<model>`: 20
new texts of 6 words, each a `SELECT embed(…)`, sent together; ms per query, best /
median of 21; tests/bench.py prints these rounded to 0.1 ms):

| Benchmark | main | this branch | this branch, printf |
|---|---|---|---|
| embed_query_potion | 0.059 / 0.066 | 0.043 / 0.049 (x1.35) | 0.056 / 0.060 |
| embed_query_minilm | 0.340 / 0.376 | 0.331 / 0.357 (x1.05) | 0.339 / 0.368 |
| the same at 19:55 UTC (main 5037f68), potion | 0.073 / 0.083 | 0.050 / 0.064 | 0.063 / 0.082 |
| the same at 20:30 UTC, potion | 0.079 / 0.101 | 0.053 / 0.074 | |

Whole processes on a file of 5,000 vectors of 384 numbers (`python3 tools/ab.py -n 7
--db v.db --sql Q.sql MAIN/minidb ./minidb`; median s, the outputs have the same md5):

| Statement | main | this branch | |
|---|---|---|---|
| `SELECT v FROM t;` (1.9 million numbers) | 0.274 | 0.079 | x3.5 |
| `SELECT vec_to_json(v) FROM t;` | 2.142 | 0.134 | x16 |
| 200 x `SELECT id, v FROM t ORDER BY vec_distance_cosine(v, (SELECT v FROM t WHERE id = 7)) LIMIT 10;` | 0.236 | 0.156 | x1.5 |

The engine alone, 2,000 statements `SELECT embed('six words', 'potion');` in one process
(start and model included): 94 -> 35 ms with MINIDB_STATEMENTS=serial, 63-88 -> 23-29 ms
by default. Benchmarks that print no vectors run the same code as before.

## Tests
At 0b661c1:
- `tools/gate.sh`: ok with the default (digits) and with `MINIDB_VECTOR_TEXT=printf`
  (full run 6388/6388, checking build, unit tests, probes, sql_regress, quick checking
  run). Before the merge (at 625e0e9) both passed too, the second at its second try: the
  first stopped at `probe_cold_write.py --rounds 12 --seed 145202`, which fails the same
  way on main 5037f68 (see Risks).
- `tools/vecfmt_all.sh 2` (new; 37 minutes of each core here): all 4,294,967,296 floats,
  0 differ from printf. 922,746,878 are left to printf in a row (below 1.1e-22,
  subnormal, not finite), 1,772 more in a text (near an edge, see above).
- `unittests/test_vecfmt.c` (new, 3 s in the checking build): the edges (powers of two
  and of ten and their neighbours, whole numbers, halves, zeros, not finite), decimals
  of 1 to 9 digits at any size, 300,000 random floats, each against printf itself, in
  both forms, and the two public calls for whatever number.
- `tools/test_all_methods.sh`: 33 methods ok, digits and printf 1820/1820 each.
- `CC=clang ./build.sh` ok, its quick run 1820/1820 (`CC=clang ./build.sh check` cannot
  be built on this machine, on main neither: clang's sanitizer headers are missing; no
  gcc-12 here). `tools/warnings.sh src/vecfmt.c src/value.c src/vector.c
  src/methods.c`: none. `tools/macos.sh` ok. `tools/arm64.sh` 1820/1820.

## Changes
- `src/vecfmt.c`, `src/vecfmt.h` (new, 283 + 44 lines): the digits, both forms, and
  printf's way for the rest and for method printf.
- `src/value.c` (value_to_json), `src/vector.c` (vector_to_json): call them; the loops
  with printf moved into vecfmt.c unchanged.
- `src/methods.c`: the area `vector_text` with its two methods.
- `unittests/test_vecfmt.c`, `tools/vecfmt_all.sh` (new): see Tests.
- `tools/embed_query_ab.py` (new): the timed part of `embed_query_<model>` for several
  programs in turn, in ms with four digits.
Nothing in the file format, `build.sh` or the core types. `unsigned __int128` is used
as in `realtext.c` and `value.c`.

## Risks and open points
- The claim is "the same bytes as printf for every float"; it rests on the run over all
  2^32 with glibc's printf and strtod. Another C library's `%g` must give the same
  bytes (C fixes them), so method printf is what would differ there, not digits.
- A find for main, not from this branch: `python3 tools/probe_cold_write.py --bin
  ./minidb --rounds 12 --seed 145202` fails on main 5037f68 and here alike: "seed 145213
  batch 53: files differ", the cold side keeps a row `[1597, 21, "dflt", 29]` that the
  warm side does not have, and its integrity check says "non-unique entry in index b_v".
- Rows still carry nine digits a number. The shortest digits (approach 2) would make
  answers about a tenth shorter for the client to parse.

## Log (newest first)
2026-12-24 21:20 UTC: merged main 14e5dd2, both gates, all methods, clang, the numbers
again next to that main: ready.
2026-12-24 20:35 UTC: the run over all floats ended: 0 differ. Gates at 625e0e9.
2026-12-24 19:50 UTC: vecfmt.c with both forms, unit test, first numbers (2,000 potion
queries 94 -> 35 ms). A decimal exactly halfway between two floats is decided here (a
double holds it exactly); only those near an edge and not on it go to printf.
2026-12-24 19:35 UTC: branch made from main 5037f68; measured where the time of
`embed_query_potion` goes.
