-- One table with indexes: rows equal in ORDER BY (or without one) come in the order of the index SQLite reads (covering.c one_table, joincost.c access_row_order).
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b TEXT COLLATE NOCASE, c REAL);
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 60) INSERT INTO t SELECT v, v * 7 % 10, substr('xyzXYZ', 1 + v * 5 % 6, 1), v * 11 % 4 / 2.0 FROM g;
CREATE INDEX t_a ON t (a);
CREATE INDEX t_ba ON t (b, a);
CREATE INDEX t_c ON t (c DESC, b);
SELECT id FROM t WHERE a > 3 ORDER BY c;
SELECT id FROM t WHERE a > 3 ORDER BY c DESC LIMIT 9;
SELECT id, a FROM t WHERE a > 6;
SELECT id FROM t WHERE id > 20 ORDER BY b LIMIT 12;
SELECT id FROM t WHERE id > 20 ORDER BY b DESC LIMIT 12;
SELECT id, c FROM t WHERE a > 3 ORDER BY b, c LIMIT 12;
SELECT id FROM t WHERE a IN (3, 1, 9);
SELECT id FROM t WHERE a = 3 ORDER BY b;
SELECT DISTINCT c FROM t WHERE a > 2;
SELECT a, group_concat(id) FROM t WHERE c > 0 GROUP BY a;
SELECT id FROM t ORDER BY b COLLATE BINARY LIMIT 8;
SELECT id, lag(id) OVER (ORDER BY b) AS l FROM t WHERE id > 30 LIMIT 8;
SELECT id, row_number() OVER (PARTITION BY a ORDER BY c) AS rn FROM t LIMIT 14;
