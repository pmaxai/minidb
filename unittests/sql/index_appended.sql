-- An index with rows deleted and appended since it was built: the first lookup reads it as it is, the second of the same statement builds it again, and what the first one found stays readable.
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b REAL, note TEXT);
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 600) INSERT INTO t SELECT v * 2, v % 17, (v % 40) / 4.0, 'n' || v % 23 FROM g;
CREATE INDEX t_a ON t (a);
CREATE INDEX t_bn ON t (b, note);
DELETE FROM t WHERE id % 7 = 0;
INSERT INTO t (a, b, note) VALUES (77, 2.5, 'n3');
SELECT id FROM t WHERE a = 5 LIMIT 3;
DELETE FROM t WHERE id % 11 = 0;
INSERT INTO t (a, b, note) VALUES (78, 2.5, 'n3');
SELECT x.id, y.id FROM t x JOIN t y ON y.a = x.a AND y.id > x.id WHERE x.a = 6 ORDER BY x.id, y.id LIMIT 4;
DELETE FROM t WHERE id % 13 = 0;
INSERT INTO t (a, b, note) VALUES (79, 2.5, 'n3');
SELECT x.id, (SELECT count(*) FROM t y WHERE y.a = x.b) FROM t x WHERE x.a = 8 LIMIT 4;
DELETE FROM t WHERE id % 17 = 0;
INSERT INTO t (a, b, note) VALUES (80, 9.75, 'n3');
SELECT b, note, count(*), min(id) FROM t WHERE b = 9.75 GROUP BY b, note LIMIT 3;
