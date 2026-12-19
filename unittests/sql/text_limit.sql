-- Texts and blobs past 256 MiB fail with too_complex instead of
-- exhausting memory (||, replace, hex, quote, group_concat check it).
SELECT length(replace(replace(replace(replace(replace(replace(replace(replace(replace('a', 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'));
WITH RECURSIVE c(s, n) AS (SELECT 'abcdefgh', 1 UNION ALL SELECT s || s, n + 1 FROM c WHERE n < 30)
SELECT n, length(s) FROM c ORDER BY n DESC LIMIT 1;
SELECT 'a' || 'b', hex('ab'), quote('it''s'), replace('abc', 'b', 'xx'), length(group_concat('ab')) FROM (SELECT 1 UNION ALL SELECT 2);
