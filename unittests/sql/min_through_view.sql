-- min() and max() with other columns beside them through a view: the row that SQLite's index walk ends at
CREATE TABLE t(id INTEGER PRIMARY KEY, d REAL, b, k INT);
CREATE INDEX t1 ON t(b, d);
CREATE INDEX t2 ON t(d DESC, b);
CREATE VIEW v AS SELECT * FROM t;
CREATE VIEW w AS SELECT id, d, b FROM t WHERE k > 0;
INSERT INTO t VALUES (1, 5, 3, 1), (2, 1, 2, 2), (3, 1, 1, 3), (4, 1, 0, 1), (5, 5, 0, 9), (6, 5, 7, 7);
SELECT min(d), b, id FROM t;
SELECT min(d), b, id FROM v;
SELECT max(d), b, id FROM v;
SELECT max(d), b, id FROM t;
SELECT min(d), id FROM w;
SELECT min(d), id FROM (SELECT * FROM t) WHERE b > 0;
SELECT min(d), id FROM t WHERE b > 0;
SELECT id, d FROM v ORDER BY d LIMIT 1;
SELECT id, d FROM t ORDER BY d LIMIT 1;
SELECT b, min(d), id FROM v GROUP BY b;
