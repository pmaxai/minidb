-- Conditions on a compound go into its selects where SQLite has them go:
-- not into sets with a column whose collation is not BINARY, also behind
-- CAST and +; an IN (SELECT column) only into UNION ALL (push.c)
CREATE TABLE t (id TEXT COLLATE NOCASE, up TEXT, n INTEGER, v TEXT COLLATE NOCASE);
INSERT INTO t VALUES ('3', '1', 5, 'x'), ('1', '3', 2, '1'), ('2', '1', 1, '1');
CREATE TABLE k (id TEXT);
INSERT INTO k VALUES ('1'), ('2');
SELECT count(*) FROM (SELECT CAST(id AS REAL) AS b FROM t WHERE up = '7' UNION SELECT 2 FROM t) WHERE b = '2';
SELECT count(*) FROM (SELECT CAST(n AS REAL) AS b FROM t WHERE up = '7' UNION SELECT 2 FROM t) WHERE b = '2';
SELECT count(*) FROM (SELECT up AS a FROM t INTERSECT SELECT +v FROM t) WHERE a = 1;
SELECT count(*) FROM (SELECT up AS a FROM t INTERSECT SELECT v FROM t) WHERE a = 1;
SELECT count(*) FROM (SELECT up AS a FROM t INTERSECT SELECT upper(v) FROM t) WHERE a = 1;
SELECT count(*) FROM (SELECT up AS a, id AS b FROM t INTERSECT SELECT upper(v), id FROM t) WHERE a = 1;
SELECT * FROM (SELECT 1.0 AS a, id AS b FROM t UNION ALL SELECT n, id FROM t) WHERE a IN (SELECT id FROM k);
SELECT * FROM (SELECT 1 AS a EXCEPT SELECT 1.0) WHERE a IN (SELECT id FROM k);
