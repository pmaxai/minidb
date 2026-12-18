-- ORDER BY … LIMIT keeps the best k rows in a heap: same rows and tie order
-- as a stable full sort (checked against SQLite).
CREATE TABLE t (a INTEGER, b TEXT);
INSERT INTO t VALUES (3,'x'),(1,'y'),(2,'z'),(1,'w'),(NULL,'n'),(2,'q'),(1,'v'),(3,'u');
SELECT a, b FROM t ORDER BY a LIMIT 4;
SELECT a, b FROM t ORDER BY a DESC LIMIT 3 OFFSET 2;
SELECT a, b FROM t ORDER BY a NULLS LAST LIMIT 2 OFFSET 6;
SELECT a, count(*) FROM t GROUP BY a ORDER BY count(*) DESC, a LIMIT 2;
SELECT a, b FROM t ORDER BY a LIMIT 0;
SELECT a, b FROM t ORDER BY a LIMIT -1 OFFSET 6;
SELECT b FROM t ORDER BY 1 LIMIT 3;
SELECT a AS z FROM t ORDER BY z DESC LIMIT 1;
