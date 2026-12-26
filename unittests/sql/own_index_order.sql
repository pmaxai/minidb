CREATE TABLE t1 (k INTEGER, v TEXT, n REAL);
CREATE TABLE t2 (k INTEGER, w TEXT);
CREATE TABLE t3 (k INTEGER, j INTEGER);
INSERT INTO t1 SELECT value * 7919 % 211, 'v' || value, value FROM (WITH RECURSIVE g(value) AS (SELECT 1 UNION ALL SELECT value + 1 FROM g WHERE value < 3000) SELECT value FROM g);
INSERT INTO t2 VALUES (4, 'banana'), (3, '2.5'), (2, 'ABC'), (2, 'straße'), (6, ''), (1, 'abc%'), (5, 'zebra');
WITH w(c1) AS (SELECT k FROM t1 WHERE NOT EXISTS (SELECT 1 FROM t3 WHERE t3.k = t1.k AND t3.j > 5)) SELECT x.c1, (SELECT count(*) FROM w y WHERE y.c1 IS x.c1) FROM w x LIMIT 3;
WITH w(c1, c2) AS NOT MATERIALIZED (SELECT k, v FROM t1 WHERE k IN (SELECT k FROM t2)) SELECT count(DISTINCT c1), group_concat(DISTINCT c2), sum(c1) FROM w;
SELECT k, v FROM t1 WHERE k IN (SELECT k FROM t2) LIMIT 5;
