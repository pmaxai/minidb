-- The first groups, rows and values by indexes on expressions, or with DESC, of a
-- table in the file, before and after rows change
CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b INT, s TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<9000) INSERT INTO t SELECT i, i%700, i%13, CASE WHEN i % 500 THEN 'Name'||(i%800) END FROM n;
CREATE INDEX i0 ON t(a DESC);
CREATE INDEX i1 ON t(lower(s));
CREATE INDEX i2 ON t(abs(a - 300) DESC);
-- process
SELECT a, count(*) FROM t GROUP BY a LIMIT 3;
-- process
SELECT a, count(*) FROM t WHERE b = 3 GROUP BY a LIMIT 3;
-- process
SELECT a, max(b) FROM t GROUP BY a HAVING count(*) > 12 LIMIT 3;
-- process
SELECT a, count(*) FROM t GROUP BY a ORDER BY a LIMIT 3;
-- process
SELECT lower(s), count(*) FROM t GROUP BY lower(s) LIMIT 3;
-- process
SELECT lower(s), count(*), sum(b) FROM t GROUP BY lower(s) ORDER BY lower(s) DESC LIMIT 3;
-- process
SELECT lower(s), count(*) FROM t WHERE b > 11 GROUP BY 1 LIMIT 3 OFFSET 2;
-- process
SELECT abs(a - 300), count(*) FROM t GROUP BY abs(a - 300) LIMIT 3;
-- process
SELECT DISTINCT lower(s) FROM t ORDER BY lower(s) DESC LIMIT 3;
-- process
SELECT min(lower(s)), max(lower(s)) FROM t;
-- process
SELECT min(lower(s)) FROM t WHERE a > 690;
-- process
SELECT id, lower(s) FROM t WHERE a > 690 ORDER BY lower(s) DESC, id LIMIT 3;
-- process
INSERT INTO t(a, b, s) VALUES (999, 1, 'zz'), (-7, 2, 'AAA');
-- process
SELECT lower(s), count(*) FROM t GROUP BY lower(s) LIMIT 3;
-- process
SELECT lower(s), count(*), sum(b) FROM t GROUP BY lower(s) ORDER BY lower(s) DESC LIMIT 3;
-- process
SELECT abs(a - 300), count(*) FROM t GROUP BY abs(a - 300) LIMIT 3;
-- process
SELECT DISTINCT lower(s) FROM t ORDER BY lower(s) DESC LIMIT 3;
-- process
SELECT min(lower(s)), max(lower(s)) FROM t;
-- process
SELECT min(lower(s)) FROM t WHERE a > 690;
-- process
SELECT id, lower(s) FROM t WHERE a > 690 ORDER BY lower(s) DESC, id LIMIT 3;
-- process
UPDATE t SET s = 'aaaa' WHERE id = 77;
-- process
SELECT lower(s), count(*) FROM t GROUP BY lower(s) LIMIT 3;
-- process
SELECT lower(s), count(*), sum(b) FROM t GROUP BY lower(s) ORDER BY lower(s) DESC LIMIT 3;
-- process
SELECT abs(a - 300), count(*) FROM t GROUP BY abs(a - 300) LIMIT 3;
-- process
SELECT DISTINCT lower(s) FROM t ORDER BY lower(s) DESC LIMIT 3;
-- process
SELECT min(lower(s)), max(lower(s)) FROM t;
-- process
SELECT min(lower(s)) FROM t WHERE a > 690;
-- process
SELECT id, lower(s) FROM t WHERE a > 690 ORDER BY lower(s) DESC, id LIMIT 3;
-- process
DELETE FROM t WHERE a = 699;
-- process
SELECT lower(s), count(*) FROM t GROUP BY lower(s) LIMIT 3;
-- process
SELECT lower(s), count(*), sum(b) FROM t GROUP BY lower(s) ORDER BY lower(s) DESC LIMIT 3;
-- process
SELECT abs(a - 300), count(*) FROM t GROUP BY abs(a - 300) LIMIT 3;
-- process
SELECT DISTINCT lower(s) FROM t ORDER BY lower(s) DESC LIMIT 3;
-- process
SELECT min(lower(s)), max(lower(s)) FROM t;
-- process
SELECT min(lower(s)) FROM t WHERE a > 690;
-- process
SELECT id, lower(s) FROM t WHERE a > 690 ORDER BY lower(s) DESC, id LIMIT 3;
