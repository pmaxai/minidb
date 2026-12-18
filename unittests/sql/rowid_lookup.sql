-- WHERE rowid/INTEGER PRIMARY KEY = integer constant: binary search when rows
-- are in rowid order, full scan otherwise (here: -5 arrives last). Checked against SQLite.
CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 200) INSERT INTO t SELECT i * 2, 'v' || i FROM n;
INSERT INTO t VALUES (-5, 'neg');
SELECT id, v FROM t WHERE id = 40;
SELECT id, v FROM t WHERE id = 41;
SELECT v FROM t WHERE 400 = id AND v LIKE 'v%';
SELECT v FROM t WHERE rowid = -5;
SELECT count(*) FROM t WHERE id = 2 + 2;
SELECT v FROM t WHERE id = '40';
SELECT v FROM t WHERE id = 40 OR id = 42 ORDER BY v;
SELECT v FROM t WHERE id = 40 ORDER BY v LIMIT 1;
SELECT max(v) FROM t WHERE id = 1000;
SELECT (SELECT v FROM t WHERE id = o.id * 2) FROM t AS o WHERE o.id = 20;
DELETE FROM t WHERE id = 40;
SELECT id FROM t WHERE id = 40;
