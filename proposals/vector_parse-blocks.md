# Proposal: vector_parse blocks
Status: in progress
Checked at: - (branched from main f5aecbb)
Switch: MINIDB_VECTOR_PARSE=blocks (new) | numbers (what main does); asks to become the default: yes (on this branch it is: first in `methods.c`; on processors without AVX-512 VBMI2 and VPOPCNTDQ it is `numbers`)

## Idea
Every vector search is a statement with a vector of 384 numbers written out, 4.5 KB of
text, and reading these numbers takes 5.5-6 us of a statement (36 cycles a number on this
machine): as much as the search's pass over its lists' centroids. main reads them one
after the other (`src/vector.c`): each number is found by where the one before it ended,
its 16 bytes are classified, its digits gathered by a shuffle and divided by a power of
ten. A version that looked for the commas first (EXPERIMENTS "Vector literal parsing",
2026-12-22) gained 4%: the work per number stayed.

Approaches considered:
1. **blocks** (built): the commas of 64 bytes are found by one comparison and their places
   written out by one `vpcompressb` (5 cycles a block of 64 bytes). Then four numbers at a
   time: one load of the 64 bytes they lie in; what is known of each (where it starts, how
   long it is, where its dot is, how many blanks and signs stand in front) is worked out
   for the four at once in 64-bit lanes whose bits are the 64 characters; one `vpermb`
   moves the digits of all four to the ends of 16 bytes each, without their dots; three
   multiply-adds make two halves of eight digits; one division by the four powers of ten,
   one conversion to floats. No number waits for another. Expected: a third of the time.
2. **one number at a time, without the division**: multiply by the reciprocal power of
   ten and repair the rare result that lies near a float's rounding border. Saves the
   13 cycles of a division's latency, which does not bound anything once numbers no longer
   wait for each other; the rest of the work stays. Not built.
3. **unusual: no text at all for a vector that was sent before**: keep the floats of the
   last vectors by a hash of their text. A search loop that sends the same query twice
   would pay nothing; the benchmarks and most clients send every vector once. Not built.

The floats are the same: a whole number of at most 16 digits below 2^53, divided by a
power of ten that is a double itself, is rounded once, which is the text's nearest double
(what `parse_double` gives), and that is rounded to a float. Whatever is not of the plain
kind (an exponent, more than 16 characters, other spaces than blanks in front, a text that
is no list of numbers) is read by main's code as before, number by number or as a whole,
so errors and their texts are main's.

## Results (date, machine: nproc and CPU model, data size)
None yet.

## Tests
None yet.

## Changes
None yet.

## Risks and open points

## Log (newest first)
2027-01-01 22:00 UTC: found while measuring the exact walk (exp/list_codes-centred): a
search statement over a table of one row takes 15 us, a third of it the vector's text.
Prototype outside the engine (random texts: the same floats in 300,000 of 300,000 that
both read): one by one 35.6 cycles a number, four at a time with the numbers' places
worked out one by one 17.9, worked out for the four at once 11.8. Built the last into
`src/vecblocks.c`, `vector_from_json` calls it for texts of 96 bytes and more. Next:
measure in the engine, unit test and probe, gate.
