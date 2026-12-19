-- filter_scan columns: scans of 2048+ rows test WHERE's leading
-- `column op number` terms on contiguous column copies (block by block);
-- NULLs, reals and text in numeric columns, other terms after them, an
-- early LIMIT, changes between queries.
CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b REAL, c TEXT, d);
WITH RECURSIVE r(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM r WHERE x < 6000)
INSERT INTO t SELECT x,
  CASE WHEN x % 97 = 0 THEN NULL WHEN x % 89 = 0 THEN 'txt' WHEN x % 83 = 0 THEN x % 50 + 0.5 ELSE x % 50 END,
  (x * 7919 % 1009) / 10.0, 'n' || (x % 13),
  CASE WHEN x % 7 = 0 THEN 'x' WHEN x % 5 = 0 THEN NULL ELSE x % 11 END
FROM r;
SELECT count(*), sum(id) FROM t WHERE a = 7;
SELECT count(*), sum(id) FROM t WHERE 7 > a AND b >= 50.5;
SELECT id, a, b FROM t WHERE a = 2.5 ORDER BY id LIMIT 4;
SELECT count(*) FROM t WHERE a <> 3 AND c LIKE 'n1%';
SELECT count(*) FROM t WHERE a IS NULL;
SELECT count(*) FROM t WHERE d < 5 AND d >= 2;
SELECT id FROM t WHERE a > 45 LIMIT 3;
SELECT id FROM t WHERE a > 45 AND b < 10 ORDER BY b DESC, id LIMIT 3;
SELECT a, count(*) FROM t WHERE a >= 48 GROUP BY a;
UPDATE t SET a = 1000 WHERE id % 1000 = 1;
SELECT id FROM t WHERE a = 1000;
DELETE FROM t WHERE a < 10 AND id % 3 = 0;
INSERT INTO t VALUES (7001, 1000, 1.5, 'z', 'q');
SELECT count(*), max(id) FROM t WHERE a = 1000 OR a < 1;
SELECT count(*) FROM t WHERE a < 10;
