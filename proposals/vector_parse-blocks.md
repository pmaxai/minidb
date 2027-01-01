# Proposal: vector_parse blocks
Status: in progress
Checked at: - (branched from main f5aecbb; the gate is running on 8e39676)
Switch: MINIDB_VECTOR_PARSE=blocks (new) | numbers (what main does); asks to become the default: yes (on this branch it is: first in `methods.c`; on processors without AVX-512 VBMI2 and VPOPCNTDQ it is `numbers`)

## Idea
Every vector search is a statement with a vector of 384 numbers written out, 4.5 to 5 KB of
text, and reading these numbers takes 5.7 us of a statement (36 cycles a number on this
machine): as much as a search's pass over its lists' centroids, and a third of what a
search statement costs over a table of one row. main reads them one after the other
(`src/vector.c`): each number is found by where the one before it ended, its 16 bytes are
classified, its digits gathered by a shuffle and divided by a power of ten. A version that
looked for the commas first (EXPERIMENTS "Vector literal parsing", 2026-12-22) gained 4%:
the work per number stayed.

Approaches considered:
1. **blocks** (built, `src/vecblocks.c`): the commas of 64 bytes are found by one
   comparison and their places written out by one `vpcompressb` (5 cycles a block of 64
   bytes). Then four numbers at a time: one load of the 64 bytes they lie in; what is
   known of each (where it starts, how long it is, where its dot is, how many blanks and
   signs stand in front) is worked out for the four at once, in 64-bit lanes whose bits
   are the 64 characters; one `vpermb` moves the digits of all four to the ends of 16
   bytes each, without their dots; three multiply-adds make two halves of eight digits;
   one division by the four powers of ten, one conversion to floats. No number waits for
   another.
2. **one number at a time, without the division**: multiply by the reciprocal power of
   ten and repair the rare result that lies near a float's rounding border. Saves the
   13 cycles of a division's latency, which bounds nothing once numbers no longer wait
   for each other; the rest of the work per number stays. Not built.
3. **unusual: no text at all for a vector that was sent before**: keep the floats of the
   last vectors by a hash of their text. A loop that sends the same query twice would pay
   nothing; the benchmarks and most clients send every vector once. Not built.

The floats are the same as main's: a whole number of at most 16 digits below 2^53,
divided by a power of ten that is a double itself, is rounded once, which is the text's
nearest double (what `parse_double` gives), and that is rounded to a float. Whatever is
not of the plain kind (an exponent, more than 16 characters, other spaces than blanks in
front of a number, a text that is no list of numbers) is read by main's code as before,
number by number or as a whole, so errors and their texts are main's.

## Results (2027-01-01, 2 cores, Intel Xeon 2.30 GHz with AVX-512 and AMX)
The kernel alone (a text of 384 numbers of nine digits, 5.2 KB; cycles of the time stamp
counter): one by one 35.6 a number; four at a time 11.8 (17.9 while each number's place,
length and dot were still worked out one by one), plus 5.3 a block of 64 bytes for the
commas: 13,700 -> 4,900 cycles a text, 5.9 -> 2.1 us.

In the engine (`tools/vector_parse_ab.py`; the machine was slow and uneven that hour, its
memory at 10 GB/s where it had read 18: only pairs compare):

| | numbers (main) | blocks | |
|---|---|---|---|
| a statement that only reads a vector (`SELECT vec_dims(v) FROM (SELECT vector('[…]') AS v)`), 20,000 of them through a process of each in turn, medians of 7: processor | 25.2 us | 19.3 us | -5.9 us |
| … wall, a statement | 12.9 us | 10.0 us | x1.29 |
| 200,000 rows, index, 50 searches a block, two processes in turn, 301 pairs: target 0.95 | 88.5 us a search | 85.7 | x1.033, processor 129.6 -> 123.6 us |
| … cat < 50 | 105.4 | 101.8 | x1.036, 153.5 -> 150.2 |
| … sub = 7 | 66.0 | 64.3 | x1.026, 95.7 -> 89.7 |
| … exact, cat < 10 | 79.5 | 78.4 | x1.014, 113.6 -> 107.6 |

An earlier run of the same (401 pairs, the machine faster): target 0.95 53.7 -> 51.8 us a
search (x1.037, processor 83.3 -> 78.8), sub = 7 40.4 -> 39.8 (x1.015), exact cat < 10
49.0 -> 47.6 (x1.028).

`tests/bench.py` itself with the methods in turn (`tools/method_ab.py vector_parse numbers
blocks -n 6`): the vector benchmarks between x0.80 and x1.26, as many above 1 as below; a
gain of 2-4% is not to be seen in six runs of 3 to 8 ms each that hour. What the tables
say applies to every benchmark whose statements carry a vector: the 12 vec1m searches,
vec1m_scan, vec_exact, vec_index_query, vec_filter50, vec_filter1 (each 2-6 us of
processor time less a search, of 60 to 190).

Commands to repeat them: `python3 tools/vector_parse_ab.py -n 7 --blocks 301 --parts
"r95;r95 cat < 50;r95 sub = 7;exact cat < 10"`.

## Tests
None yet (the gate is running).

## Changes
- `src/vecblocks.c`, `vecblocks.h` (new): `vecblocks_count` (commas and one),
  `vecblocks_numbers` (a piece of 2 KB at a time: its commas, then four numbers at a time
  or one by one), nothing allocated.
- `src/vector.c`: `vector_from_json` tries it for texts of 96 bytes and more that begin
  with `[` and end with `]`; `vector_number_between` (main's way for one number).
- `src/methods.c`: the area. `unittests/test_vecparse.c`, `tools/probe_vec_parse.py`,
  `tools/vector_parse_ab.py`, `tools/gate_probes.sh` (two lines).
- Nothing in the file format, `build.sh`, the core types, `tests/`, `docs/`.

## Risks and open points
- Only processors with AVX-512 VBMI, VBMI2 and VPOPCNTDQ (Intel from Ice Lake, AMD from
  Zen 4) take the new way; others, and ARM64, read as before. An AVX2 version (two numbers
  at a time, `vpshufb` per number) would gain less: not built.
- A statement's text is still passed over several times besides (main's `src/reader.c`
  and lexer, not touched): `text_position` 0.6 us of a search statement with a vector,
  the reader's `scan` 0.4, the copy for the thread that runs it 0.4, the lexer's `quoted`
  0.5, `embed_ahead_scan`'s `mentions` 0.2.

## Log (newest first)
2027-01-01 23:00 UTC: measured in the engine (tables above); unit test (random texts both
ways, every number length at every place of a piece's end), probe through the engine with
both methods, clang, portable build, arm64.sh, macos.sh, warnings.sh. The gate is running
(blocks, then numbers). Next: its result into "Tests", then ready.
2027-01-01 22:00 UTC: found while measuring the exact walk (exp/list_codes-centred): a
search statement over a table of one row takes 15 us, a third of it the vector's text.
Prototype outside the engine (random texts: the same floats in 300,000 of 300,000 that
both read): one by one 35.6 cycles a number, four at a time with the numbers' places
worked out one by one 17.9, worked out for the four at once 11.8. Built the last into
`src/vecblocks.c`.
