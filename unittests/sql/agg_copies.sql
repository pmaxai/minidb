-- Aggregates over exact index/rowid slices and whole tables read the
-- column copies from the second query on (aggscan.c): mixed types,
-- NULLs, overflow to real, bare columns, changes in between.
CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b REAL, c TEXT);
WITH RECURSIVE r(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM r WHERE i < 3000) INSERT INTO t SELECT i, i % 17, i / 3.0, 'x' || (i % 101) FROM r;
INSERT INTO t VALUES (5000, NULL, NULL, NULL), (5001, 'abc', 'zz', 7), (5002, 9223372036854775807, 1e308, 2.5);
CREATE INDEX t_b ON t (b);
SELECT count(*), sum(a), avg(b), min(a), max(b), total(a), count(a), c FROM t WHERE b BETWEEN 10 AND 500;
SELECT count(*), sum(a), avg(b), min(a), max(b), total(a), count(a), c FROM t WHERE b BETWEEN 10 AND 500;
SELECT count(*), sum(a), avg(b), min(a), max(a), c, id FROM t;
SELECT count(*), sum(a), avg(b), min(c), max(a), c, id FROM t WHERE id BETWEEN 100 AND 2000;
SELECT count(*), sum(a), avg(b), min(c), max(a), c, id FROM t WHERE id BETWEEN 100 AND 2000;
SELECT max(a), c, id FROM t WHERE id BETWEEN 100 AND 5002;
SELECT max(a), c, id FROM t WHERE id BETWEEN 100 AND 5002;
SELECT sum(a) FROM t WHERE id >= 4000;
SELECT sum(a) FROM t WHERE id >= 100;
SELECT min(b), max(b), sum(b), c FROM t WHERE b > 100;
SELECT min(b), max(b), sum(b), c FROM t WHERE b > 100;
SELECT count(*) FROM t WHERE b < 50 HAVING count(*) > 10;
SELECT count(*) FROM t WHERE b < 50 HAVING count(*) > 10;
SELECT sum(a) + 1, avg(a) * 2 FROM t WHERE b >= 0 ORDER BY 1;
SELECT sum(a) + 1, avg(a) * 2 FROM t WHERE b >= 0 ORDER BY 1;
SELECT count(*), sum(a) FROM t WHERE b BETWEEN 2000 AND 1000;
SELECT count(*), sum(a) FROM t WHERE b BETWEEN 2000 AND 1000;
UPDATE t SET a = 1000 WHERE id = 150;
SELECT sum(a), max(a), c FROM t WHERE id BETWEEN 100 AND 2000;
SELECT sum(a), max(a), c FROM t WHERE id BETWEEN 100 AND 2000;
INSERT INTO t VALUES (6000, 9223372036854775807, 200.5, 'big');
SELECT sum(a), total(a), avg(a), min(b) FROM t WHERE b BETWEEN 100 AND 300;
SELECT sum(a), total(a), avg(a), min(b) FROM t WHERE b BETWEEN 100 AND 300;
DELETE FROM t WHERE id % 3 = 0;
SELECT count(*), count(a), sum(a), min(a), max(a), c FROM t;
SELECT count(*), count(a), sum(a), min(a), max(a), c FROM t;
UPDATE t SET a = 2.5 WHERE id = 1000;
SELECT sum(a), min(a), max(a) FROM t WHERE id BETWEEN 900 AND 1100;
SELECT sum(a), min(a), max(a) FROM t WHERE id BETWEEN 900 AND 1100;
