-- lookups by several columns of an index (ixpick.c), as sqlite3 finds them
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b TEXT, c REAL, d);
INSERT INTO t SELECT value, value % 7, 'k' || (value * 13 % 50), (value * 31 % 97) / 2.0, value * 7919 % 10007 FROM (WITH RECURSIVE g(value) AS (SELECT 1 UNION ALL SELECT value + 1 FROM g WHERE value < 6000) SELECT value FROM g);
INSERT INTO t VALUES (7001, NULL, 'k1', 1, 1), (7002, 3, NULL, 2, 2), (7003, 3, 'k5', NULL, 3);
CREATE INDEX t_abd ON t(a, b, d);
CREATE INDEX t_ad ON t(a, d);
CREATE UNIQUE INDEX t_db ON t(d, b, c);
CREATE INDEX t_c ON t(c);
SELECT id FROM t WHERE a = 3 AND b = 'k5' AND d < 900 ORDER BY id;
SELECT id FROM t WHERE a = 3 AND b = 'k5' AND d < 900 ORDER BY id;
EXPLAIN QUERY PLAN SELECT id FROM t WHERE a = 3 AND b = 'k5' AND d < 900;
SELECT id, d FROM t WHERE a = 3 ORDER BY d DESC LIMIT 4;
SELECT id, d FROM t WHERE a = 3 ORDER BY d DESC LIMIT 4;
EXPLAIN QUERY PLAN SELECT id, d FROM t WHERE a = 3 ORDER BY d DESC LIMIT 4;
SELECT id, b, d FROM t WHERE a IN (3, 5, 3, NULL) AND b = 'k7' AND d BETWEEN 100 AND 1500 ORDER BY id;
SELECT id, b, d FROM t WHERE a IN (3, 5, 3, NULL) AND b = 'k7' AND d BETWEEN 100 AND 1500 ORDER BY id;
SELECT id FROM t WHERE a IS NULL;
SELECT id FROM t WHERE a IS NULL AND b = 'k1';
SELECT count(*) FROM t WHERE a = NULL AND b = 'k1';
SELECT id FROM t WHERE a = 3 AND b IS NULL;
SELECT id FROM t WHERE a = 3 AND b = 'k5' AND c IS NULL;
SELECT min(d), max(d) FROM t WHERE a = 4;
SELECT max(d) FROM t WHERE a = 4 AND d < 500;
SELECT max(d) FROM t WHERE a = 4 AND d < 500;
-- changes in between: the index follows
INSERT INTO t VALUES (8001, 3, 'k5', 0, 20001), (8002, 3, 'k5', 0, -5);
UPDATE t SET d = 20002 WHERE id = 3;
DELETE FROM t WHERE a = 3 AND b = 'k5' AND d BETWEEN 100 AND 200;
SELECT id, d FROM t WHERE a = 3 AND b = 'k5' AND d < 300 ORDER BY d;
SELECT id, d FROM t WHERE a = 3 ORDER BY d DESC LIMIT 4;
-- correlated: each outer row looks up both columns
CREATE TABLE o (id INTEGER PRIMARY KEY, a INT, d INT);
INSERT INTO o VALUES (1, 3, 100), (2, 4, 50), (3, NULL, 5), (4, 3, 30000);
SELECT id, (SELECT max(x.d) FROM t x WHERE x.a = o.a AND x.d < o.d) FROM o;
SELECT id, (SELECT x.id FROM t x WHERE x.a = o.a AND x.d <= o.d ORDER BY x.d DESC LIMIT 1) FROM o;
-- a small table with an automatic index, then an index walked for max()
CREATE TABLE s (id INTEGER PRIMARY KEY, a INT, b TEXT, d);
INSERT INTO s SELECT value, value % 3, substr('zzxy', value % 4 + 1, 1 + (value % 4 = 0)), value * 7919 % 1009 FROM (WITH RECURSIVE g(value) AS (SELECT 1 UNION ALL SELECT value + 1 FROM g WHERE value < 400) SELECT value FROM g);
CREATE INDEX s_bda ON s(b, d, a);
SELECT o.id, (SELECT sum(x.d) FROM s x WHERE x.a = o.a) FROM o;
SELECT max(d) FROM s x WHERE x.b <> 'zz' AND x.a = 1;
SELECT id, d FROM s WHERE b <> 'zz' AND a = 1 ORDER BY d DESC LIMIT 2;
-- join levels found by several columns (joinkeys.c)
SELECT o.id, count(*), sum(x.id) FROM o JOIN t x ON x.a = o.a AND x.d < o.d GROUP BY o.id;
SELECT o.id, x.id FROM o LEFT JOIN t x ON x.a = o.a AND x.b = 'k' || o.id AND x.d < 300 ORDER BY o.id, x.id;
SELECT count(*) FROM t x JOIN t y ON y.a = x.a AND y.b = x.b AND y.d = x.d WHERE x.id < 500;
SELECT o.id, y.id FROM o JOIN t y ON o.d = y.d AND y.b = 'k' || (y.d * 0 + 39) ORDER BY 1, 2;
SELECT o.id, count(x.id) FROM o LEFT JOIN t x ON x.a = o.a AND x.d BETWEEN o.d AND o.d + 50 GROUP BY o.id;
EXPLAIN QUERY PLAN SELECT count(*) FROM o CROSS JOIN t x ON x.a = o.a AND x.d BETWEEN o.d AND o.d + 50;
-- an OR whose sides all have an index, lists of row values, GLOB with a start (ixor.c)
SELECT id FROM t WHERE (a = 3 AND b = 'k5' AND d < 900) OR id = 77 OR (a = 4 AND d BETWEEN 100 AND 300) ORDER BY id;
SELECT id FROM t WHERE (a = 3 AND b = 'k5' AND d < 900) OR id = 77 OR (a = 4 AND d BETWEEN 100 AND 300) ORDER BY id;
SELECT id FROM t WHERE (a = 3 AND b = 'k5' AND d < 900) OR id = 77 OR (a = 4 AND d BETWEEN 100 AND 300) ORDER BY id;
EXPLAIN QUERY PLAN SELECT id FROM t WHERE (a = 3 AND b = 'k5' AND d < 900) OR id = 77 OR (a = 4 AND d BETWEEN 100 AND 300);
SELECT id, a, d FROM t WHERE (a, d) IN ((3, 20002), (4, 1), (NULL, 1), (3, 20001), (3, 20002)) ORDER BY id;
SELECT id, a, d FROM t WHERE (a, d) IN ((3, 20002), (4, 1), (NULL, 1), (3, 20001), (3, 20002)) ORDER BY id;
EXPLAIN QUERY PLAN SELECT id FROM t WHERE (a, d) IN ((3, 20002), (4, 1));
SELECT count(*), sum(id) FROM t WHERE a = 5 OR a = 6 OR a IN (1, 9);
SELECT count(*), sum(id) FROM t WHERE a = 2 AND b GLOB 'k1*';
SELECT count(*), sum(id) FROM t WHERE a = 2 AND b GLOB 'k1*';
SELECT count(*) FROM t WHERE a = 5 OR a = '6' OR +b = 'k5';
SELECT count(*) FROM t WHERE (a = 5 OR d > 9000) AND (b = 'k1' OR b = 'k2');
