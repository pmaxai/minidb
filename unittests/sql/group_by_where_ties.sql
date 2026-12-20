-- Ties of ORDER BY count(*) DESC after GROUP BY come in descending group
-- order when SQLite groups with a sorter: it takes WHERE's equality, IN
-- or two-sided range on an indexed column or the rowid over walking the
-- GROUP BY column's index (a one-sided range does not win).
CREATE TABLE t (id INTEGER PRIMARY KEY, g INTEGER, a INTEGER, h INTEGER);
INSERT INTO t VALUES (1, 1, 5, 0), (2, 2, 5, 1), (3, 3, 6, 0), (4, 1, 6, 1), (5, 2, 7, 0), (6, 3, 7, 1), (7, 4, 5, 0), (8, 4, 6, 1);
CREATE INDEX tg ON t (g);
CREATE INDEX ta ON t (a);
SELECT g, count(*) FROM t GROUP BY g ORDER BY 2 DESC;
SELECT g, count(*) FROM t WHERE id BETWEEN 1 AND 8 GROUP BY g ORDER BY 2 DESC;
SELECT g, count(*) FROM t WHERE id > 0 GROUP BY g ORDER BY 2 DESC;
SELECT g, count(*) FROM t WHERE a = 5 GROUP BY g ORDER BY 2 DESC;
SELECT g, count(*) FROM t WHERE a IN (5, 6) GROUP BY g ORDER BY 2 DESC;
SELECT g, count(*) FROM t WHERE a > 4 AND a < 8 GROUP BY g ORDER BY 2 DESC;
SELECT g, count(*) FROM t WHERE a > 4 GROUP BY g ORDER BY 2 DESC;
SELECT g, count(*) FROM t WHERE h = 0 GROUP BY g ORDER BY 2 DESC;
SELECT g, count(*) FROM t WHERE g BETWEEN 1 AND 4 GROUP BY g ORDER BY 2 DESC;
SELECT a, count(*) FROM t WHERE g IN (1, 2, 3, 4) GROUP BY a ORDER BY 2 DESC;
SELECT h, count(*) FROM t WHERE a = 5 GROUP BY h ORDER BY 2 DESC;
