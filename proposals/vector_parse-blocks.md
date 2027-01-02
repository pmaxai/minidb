# Proposal: vector_parse blocks
Status: ready
Checked at: 8e39676 (on main f5aecbb, the latest: nothing to merge; the commits after it change only this file and where the probe's two lines stand in tools/gate_probes.sh)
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

In the engine (`tools/vector_parse_ab.py`), three times that day; the machine was twice as
slow in the second run as in the others (its memory at 10 GB/s, else 18), so only the
pairs of a run compare. A statement that only reads a vector is `SELECT vec_dims(v) FROM
(SELECT vector('[…]') AS v)`, 20,000 of them through a process of each method in turn,
medians of 7; the searches are blocks of 50 over 200,000 rows with an index, sent to two
processes in turn, 301 pairs (401 in the first run), medians.

| | numbers (main) | blocks | |
|---|---|---|---|
| a statement that only reads a vector: processor (runs 2, 3) | 25.2 / 15.0 us | 19.3 / 10.2 us | -5.9 / -4.8 us |
| … wall, a statement (runs 2, 3) | 12.9 / 8.1 us | 10.0 / 8.5 us | x1.29 / x0.95 (the thread that reads the input bounds it) |
| search, target 0.95: wall (runs 1, 2, 3) | 53.7 / 88.5 / 55.5 us | 51.8 / 85.7 / 54.5 | x1.037 / x1.033 / x1.019 |
| … processor a search | 83.3 / 129.6 / 83.1 us | 78.8 / 123.6 / 80.4 | -4.5 / -6.0 / -2.7 us |
| … cat < 50 (runs 2, 3) | 105.4 / 67.3 | 101.8 / 65.7 | x1.036 / x1.024; processor -3.3 / -3.9 us |
| … sub = 7 | 40.4 / 66.0 / 40.6 | 39.8 / 64.3 / 41.6 | x1.015 / x1.026 / x0.974; processor -3.5 / -6.0 / +2.0 us |
| exact, cat < 10 | 49.0 / 79.5 / 50.4 | 47.6 / 78.4 / 49.5 | x1.028 / x1.014 / x1.018; processor -3.0 / -6.0 / -2.0 us |

So: 3 to 6 us of processor time less for every statement that carries a vector of 384
numbers, which is 1 to 4% of a search's time in a block (two threads share the work), with
one of ten cells the other way (a block's time differs by 2-3% from pair to pair).

`tests/bench.py` itself with the methods in turn (`tools/method_ab.py vector_parse numbers
blocks -n 6`): the vector benchmarks between x0.80 and x1.26, as many above 1 as below; a
gain of 2-4% is not to be seen in six runs of 3 to 8 ms each that hour. What the tables
say applies to every benchmark whose statements carry a vector: the 12 vec1m searches,
vec1m_scan, vec_exact, vec_index_query, vec_filter50, vec_filter1 (each 2-6 us of
processor time less a search, of 60 to 190).

Commands to repeat them: `python3 tools/vector_parse_ab.py -n 7 --blocks 301 --parts
"r95;r95 cat < 50;r95 sub = 7;exact cat < 10"`.

## Tests
- `unittests/test_vecparse.c` (main's, extended): 60,000 random texts read both ways
  (nine digits, many digits, whole numbers, exponents, blanks, and what does not belong:
  letters, doubled commas, signs alone, brackets): whenever the blocks read a text, one by
  one reads it too and gives the same floats bit for bit (31,000+ texts; the others are
  left to main's code); numbers of 1 to 20 characters at every place of a piece's end and
  of the text's end; `-0`, `.5`, `5.`, 16 digits below and above 2^53 in every place of a
  group of four.
- `tools/probe_vec_parse.py` (new, in `tools/gate_probes.sh` for both builds): the same
  statements through the engine with both methods, `vector('…')` printed again and as
  rows of an INSERT, answers and error texts compared: 0 of 3,000 statements differ
  (seeds 1-3, 5, 6, and the gate's; also the portable build and clang's).
- The steps of `tools/gate.sh` (a copy that goes on when `gate_probes.sh` reports a
  probe) at 8e39676, with blocks (the default here) and with `MINIDB_VECTOR_PARSE=numbers`:
  all ok: full run 6388/6388, checking quick run 1820/1820, unit tests, probes, cold
  probes, races, few rows. One probe failed in the second run, and fails on main f5aecbb's
  own build with the same seed: `probe_limit_subs.py --rounds 60 --seed 849332` (1 differ).
- `CC=clang ./build.sh`, `./build.sh portable` (the instructions are asked for at run
  time: probe ok there too), `tools/warnings.sh` and `tools/macos.sh` on the changed
  sources, `tools/arm64.sh` (there the method is `numbers`): ok. No gcc-12 here.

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
2027-01-02 05:29 CET: the probe's two lines in `tools/gate_probes.sh` moved up in the list (they stood at its end,
where exp/list_codes-centred adds its own: the two branches did not merge together without a conflict). Nothing else
changed since 8e39676; `bash -n tools/gate_probes.sh`, and the two lines run by hand (seed 11): 0 differ.
2027-01-02 00:50 UTC: ready at 8e39676: the gate both ways, a third run of the
measurements on the machine after it had started anew.
2027-01-01 23:00 UTC: measured in the engine (tables above); unit test (random texts both
ways, every number length at every place of a piece's end), probe through the engine with
both methods, clang, portable build, arm64.sh, macos.sh, warnings.sh.
2027-01-01 22:00 UTC: found while measuring the exact walk (exp/list_codes-centred): a
search statement over a table of one row takes 15 us, a third of it the vector's text.
Prototype outside the engine (random texts: the same floats in 300,000 of 300,000 that
both read): one by one 35.6 cycles a number, four at a time with the numbers' places
worked out one by one 17.9, worked out for the four at once 11.8. Built the last into
`src/vecblocks.c`.
