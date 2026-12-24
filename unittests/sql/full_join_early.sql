-- a RIGHT or FULL JOIN that ends before its last row (nothing may be left behind)
CREATE TABLE t(x INT);
INSERT INTO t VALUES (1), (2), (3), (NULL), (3);
SELECT EXISTS (SELECT 1 FROM t a FULL JOIN t b ON a.x = b.x);
SELECT a.x, b.x FROM t a FULL JOIN t b ON a.x = b.x LIMIT 2;
SELECT (SELECT a.x FROM t a RIGHT JOIN t b ON a.x = b.x + 1);
SELECT count(*), count(a.x), count(b.x) FROM t a FULL JOIN t b ON a.x = b.x AND a.rowid <> b.rowid;
SELECT x FROM t WHERE x IN (SELECT b.x FROM t a RIGHT JOIN t b ON a.x = b.x WHERE a.x > 1);
SELECT a.x / 0, abs(-9223372036854775807 - a.x) FROM t a FULL JOIN t b ON a.x = b.x;
