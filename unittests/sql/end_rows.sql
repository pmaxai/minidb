-- Which of several equal rows gives the other columns: as SQLite goes through its indexes
-- (endrow.c for min and max; group.c, joincost.c for groups; covering.c for ORDER BY … LIMIT)
CREATE TABLE t (id INTEGER PRIMARY KEY, d INT, b INT, k INT);
INSERT INTO t (d, b, k) VALUES (1, 2, 1), (3, 1, 2), (3, 2, 3), (1, 1, 4), (2, 2, 5), (3, 1, 6), (1, 2, 7), (2, 1, 8), (NULL, 1, 1), (3, 2, 2), (2, 2, 3), (1, 1, 4);
CREATE TABLE u (id INTEGER PRIMARY KEY, d INT, b INT);
INSERT INTO u (d, b) VALUES (5, 1), (4, 1), (5, 2), (4, 2), (5, 1), (5, 2), (4, 1), (4, 2);
CREATE INDEX t_d ON t (d DESC);
SELECT min(d), id FROM t;
SELECT max(d), id FROM t;
SELECT max(d), id FROM t WHERE id > 2;
SELECT min(d), id, b FROM t WHERE d > 1;
SELECT max(d) AS m, id FROM t HAVING m > 0;
SELECT max(u.d), t.id, u.id FROM t JOIN u ON u.id = t.k;
SELECT t.id, u.id FROM t JOIN u ON u.id = t.k WHERE t.d > 1 ORDER BY t.d DESC LIMIT 4;
DROP INDEX t_d;
CREATE INDEX t_bd ON t (b DESC, d);
SELECT min(d), id FROM t WHERE b = 2;
SELECT max(d), id FROM t WHERE b = 2;
SELECT b, max(k), id FROM t WHERE b = 2 GROUP BY b ORDER BY b DESC;
SELECT b, group_concat(id), id FROM t GROUP BY b ORDER BY b;
SELECT b, group_concat(id), id FROM t GROUP BY b ORDER BY b DESC;
SELECT d, b, group_concat(id) FROM t GROUP BY d, b ORDER BY d, b;
SELECT t.b, min(u.d), t.id, u.id FROM t JOIN u ON u.id = t.k GROUP BY t.b ORDER BY 1;
CREATE TABLE m (id INTEGER PRIMARY KEY, x);
INSERT INTO m (x) VALUES (2), (2.0), (1.0), (1), (2);
SELECT min(x), max(x) FROM m;
CREATE INDEX m_x ON m (x DESC);
SELECT min(x) FROM m;
SELECT max(x) FROM m;
