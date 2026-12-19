-- Compound FROM-subquery / CTE columns take the affinity all cores share
-- (numeric kinds mixed: NUMERIC), else none, as SQLite; values keep their types.
CREATE TABLE t (a INTEGER, b TEXT, c REAL, d);
INSERT INTO t VALUES (1, '1', 1.0, '1'), (2, '2', 2.5, 2);
SELECT x FROM (SELECT a AS x FROM t UNION ALL SELECT b FROM t) WHERE x = '1';
SELECT x FROM (SELECT b AS x FROM t UNION ALL SELECT a FROM t) WHERE x = 1;
SELECT x FROM (SELECT d AS x FROM t UNION ALL SELECT a FROM t) WHERE x = '2';
SELECT x FROM (SELECT a AS x FROM t UNION SELECT c FROM t) WHERE x = '2.5';
SELECT x FROM (SELECT b AS x FROM t UNION ALL SELECT b FROM t) WHERE x = 1;
SELECT x FROM (SELECT a AS x FROM t UNION ALL SELECT a FROM t) WHERE x = '2';
SELECT x FROM (SELECT a + 0 AS x FROM t UNION ALL SELECT b FROM t) WHERE x = '1';
SELECT x, typeof(x) FROM (SELECT a AS x FROM t UNION ALL SELECT c FROM t);
SELECT x, typeof(x) FROM (SELECT b AS x FROM t UNION ALL SELECT b FROM t);
WITH w AS (SELECT a AS x FROM t UNION ALL SELECT c FROM t) SELECT x, typeof(x) FROM w WHERE x > '1';
