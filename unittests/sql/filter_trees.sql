-- conditions of several terms, tested on the column copies (coltree.c): same rows as SQLite
CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b REAL, c TEXT, d);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 9000)
INSERT INTO t SELECT i, CASE WHEN i % 11 = 0 THEN NULL ELSE i % 300 - 40 END, CASE WHEN i % 13 = 0 THEN NULL ELSE i % 70 / 4.0 END,
  CASE i % 6 WHEN 0 THEN 'fr' WHEN 1 THEN 'de' WHEN 2 THEN NULL WHEN 3 THEN 'a longer text' WHEN 4 THEN 'a longer one' ELSE '' END,
  CASE i % 5 WHEN 0 THEN 'x' WHEN 1 THEN i % 9 WHEN 2 THEN i % 9 + 0.5 WHEN 3 THEN x'01' ELSE NULL END FROM n;
SELECT count(*), sum(id) FROM t WHERE a IN (3, 4, 5, 77);
SELECT count(*), sum(id) FROM t WHERE a NOT IN (3, 4, 5, 77);
SELECT count(*), sum(id) FROM t WHERE a NOT IN (3, NULL);
SELECT count(*), sum(id) FROM t WHERE a IN (3, 4.0, 5.5, '6', 'x', NULL);
SELECT count(*), sum(id) FROM t WHERE a IN (1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,100,200) AND b > 3;
SELECT count(*), sum(id) FROM t WHERE a IN (1,2,3,4,5,6,7,8,9,10,11,12,13,1000000000000,-7);
SELECT count(*), sum(id) FROM t WHERE a IN (SELECT a FROM t WHERE id < 20);
SELECT count(*), sum(id) FROM t WHERE a NOT IN (SELECT a FROM t WHERE id < 20);
SELECT count(*), sum(id) FROM t WHERE a NOT IN (SELECT a FROM t WHERE id < 0);
SELECT count(*), sum(id) FROM t WHERE c IN ('fr', 'de');
SELECT count(*), sum(id) FROM t WHERE c IN ('fr', 'a longer text');
SELECT count(*), sum(id) FROM t WHERE c NOT IN ('fr', 'a longer text', '');
SELECT count(*), sum(id) FROM t WHERE c = 'fr' OR a < 0;
SELECT count(*), sum(id) FROM t WHERE NOT (c = 'fr' OR a < 0);
SELECT count(*), sum(id) FROM t WHERE NOT (c > 'a longer p' AND (b BETWEEN 3 AND 9 OR a % 7 = 3));
SELECT count(*), sum(id) FROM t WHERE b NOT BETWEEN 3 AND 9.25;
SELECT count(*), sum(id) FROM t WHERE a % 10 = 3 OR id % 1000 = 1;
SELECT count(*), sum(id) FROM t WHERE a % 10 = -3;
SELECT count(*), sum(id) FROM t WHERE d IN (3, 'x', 4.5);
SELECT count(*), sum(id) FROM t WHERE d OR d IS NULL;
SELECT count(*), sum(id) FROM t WHERE NOT d;
SELECT count(*), sum(id) FROM t WHERE d % 2 = 1 OR d = x'01';
SELECT count(*), sum(id) FROM t WHERE coalesce(a, 0) = 0;
SELECT count(*), sum(id) FROM t WHERE ifnull(c, 'fr') = 'fr' AND coalesce(b, -1) < 5;
SELECT count(*), sum(id) FROM t WHERE a IS NOT 5 AND c IS NOT 'fr';
SELECT count(*), sum(id) FROM t WHERE a IS 5 OR b IS NULL;
SELECT count(*), sum(id) FROM t WHERE (a > 100 OR c = 'de') AND length(c) = 2;
SELECT id FROM t WHERE (a = 7 OR c = 'zz') AND b IN (1, 2.5, 7.75) ORDER BY id DESC LIMIT 5;
UPDATE t SET b = 0.5 WHERE a IN (1, 2) OR c = 'a longer one' AND a > 250;
DELETE FROM t WHERE NOT (a >= -30 OR a IS NULL);
SELECT count(*), sum(id), sum(b) FROM t WHERE b = 0.5 OR a IN (-30, -31, 0);
