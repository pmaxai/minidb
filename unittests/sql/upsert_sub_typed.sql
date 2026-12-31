-- a subquery in DO UPDATE sees excluded.n as a number, also when it was given as a text (conflict on the rowid)
CREATE TABLE w (x INTEGER PRIMARY KEY, y INT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 3000) INSERT INTO w SELECT i, i % 7 FROM n;
CREATE INDEX wy ON w(y);
CREATE TABLE t (id INTEGER PRIMARY KEY, n INT);
INSERT INTO t VALUES (0, 1), (1, 1), (2, 1), (3, 1);
INSERT INTO t(id, n) VALUES (0, '3'), (1, 4), (2, '5'), (3, '66') ON CONFLICT (id) DO UPDATE SET n = (SELECT count(*) FROM w WHERE y = excluded.n);
SELECT * FROM t;
INSERT INTO t(id, n) VALUES (0, '3'), (1, 4), (2, '5'), (3, '66') ON CONFLICT (id) DO UPDATE SET n = (excluded.n IN (SELECT y FROM w));
SELECT * FROM t;
