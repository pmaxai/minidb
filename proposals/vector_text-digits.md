# Proposal: vector_text digits
Status: in progress
Checked at: -
Switch: MINIDB_VECTOR_TEXT=digits (new) | printf (what main does); asks to become the default: yes

## Idea
A vector's numbers are written with the C library: `{"vector": […]}` in a `--json` row
with `snprintf("%.9g")` per number, and a vector as text (`vec_to_json`, a vector in a
text) with up to nine `snprintf` and nine `strtod` per number (the fewest digits that
read back). Measured on main 5037f68 (2 cores, Xeon 2.30 GHz with AMX): a statement
`SELECT embed('six words …', 'potion')` takes 35-44 us in the engine, of which the
model takes 1-2 us and the 256 numbers of the answer about 30. The benchmarks
`embed_query_*` are such statements (0.067 ms a query for potion, 0.41 for minilm, best
of 15), and every query that returns vectors pays the same.

Method digits: the digits of a 32-bit float by integer arithmetic. The number is m · 2^e
with m < 2^24; its first nine digits are m · 10^p >> -e (or m << e over a power of ten)
in 128 bits, with the remainder that says how to round. From them: the nine digits of
`%.9g`, rounded as printf rounds (half to even on the exact value); or, for the text, the
fewest digits whose correctly rounded number lies inside the float's rounding interval
(the same test as "reads back", made on the integers). The bytes are the same as
printf's; numbers outside the range where 128 bits are enough (below 1e-23, not finite)
go to printf as before.

Approaches considered:
1. **Exact digits in 128 bits (this).** The same bytes, about ten times faster.
2. **Shortest digits everywhere (Ryu, Schubfach).** Fewer bytes per number in a row
   (8 digits on average instead of 9), but other bytes than now: rows are compared by
   value, so tests would pass, yet anything that keeps answers as text would differ.
   Not built; could follow as a third method.
3. **Unusual: rows in binary** (base64 of the floats) cannot be used: SPEC fixes the JSON.

## Results
None yet.

## Tests
None yet.

## Changes
Planned: `src/vecfmt.c`, `src/vecfmt.h` (new), `src/vector.c` (vector_to_json),
`src/value.c` (value_to_json), `src/methods.c` (the area), `unittests/test_vecfmt.c`.

## Risks and open points
- The same bytes as printf for every float is the claim; the unit test compares a sample
  and the edges, a tool all 2^32.

## Log (newest first)
2026-12-24 20:50 UTC: branch made from main 5037f68; measured where the time of
`embed_query_potion` goes. Next: vecfmt.c with both forms and its unit test.
