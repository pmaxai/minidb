-- What result columns are called: rowid, subqueries, views, comments
CREATE TABLE t(a INTEGER PRIMARY KEY, b);
CREATE TABLE n(x, y);
INSERT INTO t VALUES (1, 1), (2, 3), (3, 3);
INSERT INTO n VALUES (5, 6);
SELECT rowid, oid, t.ROWID, B FROM t LIMIT 1;
SELECT oid, n._rowid_, X FROM n;
SELECT * FROM (SELECT OID, B, t.A FROM t LIMIT 1);
SELECT q.rowid FROM (SELECT rowid FROM t) AS q WHERE rowid > 2;
WITH q AS (SELECT Oid, X FROM n) SELECT * FROM q;
CREATE VIEW v AS SELECT OID, B FROM t;
SELECT * FROM v LIMIT 1;
CREATE VIEW v2 AS SELECT * FROM (SELECT OID, B FROM t);
SELECT OID, * FROM v2 LIMIT 1;
CREATE TABLE c AS SELECT oid, B FROM t;
SELECT * FROM c LIMIT 1;
SELECT rowid FROM t UNION SELECT 7 ORDER BY 1 DESC LIMIT 1;
INSERT INTO n VALUES (7, 8) RETURNING oid, X;
SELECT 1 + 1 /* why */, 2 -- the end
;
-- IN with a subquery in brackets of its own, a table of a schema, a table function
SELECT a FROM t WHERE a IN ((SELECT b FROM t));
SELECT a FROM t WHERE a IN (((SELECT b FROM t)), 2);
SELECT a FROM t WHERE (a, b) IN ((SELECT 3, 3));
SELECT a FROM t WHERE a NOT IN ((SELECT b FROM t));
SELECT x FROM n WHERE x NOT IN main.t;
SELECT * FROM t INDEXED BY nosuch WHERE a = 1;
CREATE TABLE u(a INT, b INT, c TEXT UNIQUE, UNIQUE (a, b) ON CONFLICT REPLACE, UNIQUE (b, c));
PRAGMA index_list(u);
