-- A statement's output line is built in memory: past 512 MB the query
-- fails with too_complex instead of exhausting memory (fuzzer find: a
-- 100 KB text selected over a 300 x 300 join, 9 GB).
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 1000)
SELECT i, replace(replace(replace(replace(replace(replace('a', 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa'), 'a', 'aaaaaaaaaa') AS s FROM n;
SELECT 1;
