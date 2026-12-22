-- replace() counts its matches first: a text that would grow past the
-- limit fails at once (nested replaces once took 25 s to get there), and
-- matches are taken left to right without overlapping.
SELECT replace('aaaa', 'aa', 'b'), replace('aaa', 'aa', 'xyz'), replace('abc', 'b', ''), replace('', 'a', 'b'), replace('a', 'abc', 'x');
SELECT replace('héllo wörld', 'ö', 'oe'), replace('ab' || 'ab', 'ab', 'AB'), replace(123123, 23, 'x'), replace('x', 'x', NULL), replace('abc', '', 'z');
SELECT length(replace(replace(replace(replace(replace(replace('a', 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'));
SELECT length(replace(replace(replace(replace(replace(replace(replace(replace(replace('a', 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'));
