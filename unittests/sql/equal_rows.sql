-- Which of several equal values stands for them, and which of equal rows comes first, goes by SQLite's plan:
-- of each core of a compound (it runs them with the ORDER BY), of DISTINCT with ORDER BY, of joins.
CREATE TABLE a(id INTEGER PRIMARY KEY, d, b, k INT);
INSERT INTO a(d, b, k) VALUES (2.0, 1, 11), (2, 1, 6), (-1, 2, 10), (-1.0, 2, 6), (1.0, 'x', 3), (1, 'x', 3);
CREATE INDEX a0 ON a(d DESC, b DESC);
CREATE TABLE n(id INTEGER PRIMARY KEY, d TEXT COLLATE NOCASE, b, k INT);
INSERT INTO n(d, b, k) VALUES ('X', 2, 5), ('x', 2, 5), ('b', 3, 4), ('B', 3, 9), ('a', 1, 7), ('A', 1, 2);
CREATE INDEX n0 ON n(d DESC);
CREATE TABLE r(id INTEGER PRIMARY KEY, d REAL, b, k INT);
CREATE TABLE i(id INTEGER PRIMARY KEY, d INT, b, k INT);
INSERT INTO i(d, b, k) VALUES (1, 'x', 4), (2, 'y', 8);
-- the cores of a compound walk an index for its ORDER BY
SELECT d, id FROM a UNION ALL SELECT d, id FROM a ORDER BY 1 DESC;
SELECT d, id FROM a UNION ALL SELECT d, id FROM a ORDER BY 1 DESC LIMIT 3;
SELECT d, id FROM n UNION ALL SELECT d, id FROM n WHERE k > 4 ORDER BY 1;
SELECT d FROM n UNION SELECT d FROM a ORDER BY 1 DESC;
SELECT d FROM n GROUP BY d UNION SELECT d FROM i;
SELECT d, b FROM a INTERSECT SELECT d, b FROM a;
SELECT d, b FROM a EXCEPT SELECT d, b FROM i ORDER BY 1 COLLATE NOCASE;
SELECT DISTINCT d, b FROM n UNION ALL SELECT d, b FROM i LIMIT 4 OFFSET 1;
-- a COLLATE in the ORDER BY of a UNION: the merged rows are sorted once more, as a subquery's
SELECT d, b FROM r UNION SELECT d, b FROM i ORDER BY 1 COLLATE NOCASE;
SELECT d, b FROM r UNION SELECT d, b FROM i ORDER BY 1;
-- DISTINCT with the same list in ORDER BY makes groups of them
SELECT DISTINCT d, b FROM a ORDER BY 1, 2;
SELECT DISTINCT d, b FROM a ORDER BY 1 DESC, 2;
SELECT DISTINCT d, b FROM a ORDER BY 1 DESC, 2 NULLS LAST;
SELECT DISTINCT d, b FROM a ORDER BY 1 DESC;
SELECT DISTINCT d, b FROM a ORDER BY d DESC, b DESC LIMIT 2;
SELECT DISTINCT d, b FROM a WHERE k > 3 ORDER BY 1 COLLATE BINARY, 2 COLLATE BINARY;
-- ORDER BY 1 COLLATE … as if the column had been named
SELECT DISTINCT d, b FROM n ORDER BY 1 COLLATE BINARY;
SELECT DISTINCT b, d FROM n ORDER BY 2 COLLATE NOCASE DESC;
SELECT d, count(*), max(id) FROM n GROUP BY d ORDER BY 1 COLLATE BINARY;
SELECT d, b FROM a GROUP BY d ORDER BY 1 COLLATE NOCASE;
SELECT DISTINCT d AS b, b AS d FROM n ORDER BY 1 COLLATE NOCASE, d DESC;
SELECT k, (SELECT group_concat(b || d) FROM (SELECT DISTINCT d AS b, b AS d FROM n WHERE k <= i.k ORDER BY 1 COLLATE NOCASE)) FROM i;
-- NULLs at the other end: only the first column of an index gives that
CREATE TABLE z(id INTEGER PRIMARY KEY, d TEXT COLLATE NOCASE, b);
INSERT INTO z(d, b) VALUES ('a', 2), ('A', 2), (NULL, 2), (NULL, 1);
CREATE INDEX z0 ON z(b, d);
SELECT b, d, id FROM z ORDER BY 1, 2 DESC NULLS FIRST;
SELECT b, d, id FROM z ORDER BY 1 NULLS LAST, 2;
SELECT b, d, id FROM z ORDER BY 1 DESC NULLS FIRST, 2 DESC;
