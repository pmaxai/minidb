-- WHERE indexed_column = constant through a column index (colindex.c):
-- built when wanted twice at one table version, invalidated by every
-- change, with comparison affinity as SQLite applies it. Equal keys come in
-- rowid order. Checked against SQLite.
CREATE TABLE t (id INTEGER PRIMARY KEY, name TEXT, val REAL, n INTEGER, b, u TEXT UNIQUE);
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 200)
INSERT INTO t SELECT i, CASE WHEN i % 7 THEN 'n' || (i % 50) ELSE i % 13 END,
  CASE WHEN i % 11 THEN (i % 40) / 2.0 ELSE 'abc' END, CASE WHEN i % 9 THEN i % 30 END,
  CASE i % 5 WHEN 0 THEN i % 5 WHEN 1 THEN '1' WHEN 2 THEN x'01' WHEN 3 THEN NULL ELSE 4.0 END, 'u' || i FROM s;
CREATE INDEX t_name ON t (name);
CREATE INDEX t_val ON t (val);
CREATE INDEX t_n ON t (n, val);
CREATE INDEX t_b ON t (b);
SELECT group_concat(id) FROM t WHERE name = 'n3';
SELECT group_concat(id) FROM t WHERE name = 'n3';
SELECT group_concat(id) FROM t WHERE name = 5;
SELECT group_concat(id) FROM t WHERE name = 5;
SELECT group_concat(id) FROM t WHERE val = '3.0';
SELECT group_concat(id) FROM t WHERE val = '3.0';
SELECT group_concat(id) FROM t WHERE val = 'abc';
SELECT count(*), sum(id) FROM t WHERE 7 = n AND val > 2;
SELECT group_concat(id) FROM t WHERE 7 = n AND val > 2;
SELECT group_concat(id) FROM t WHERE n = '7';
SELECT group_concat(id) FROM t WHERE n = NULL;
SELECT group_concat(id) FROM t WHERE b = 1;
SELECT group_concat(id) FROM t WHERE b = 1;
SELECT group_concat(id) FROM t WHERE b = '1';
SELECT group_concat(id) FROM t WHERE b = x'01';
SELECT group_concat(id) FROM t WHERE name = CAST(5 AS INTEGER);
SELECT group_concat(id) FROM t WHERE n = CAST('7' AS TEXT);
SELECT id FROM t WHERE u = 'u77';
SELECT id FROM t WHERE u = 'u77';
SELECT count(*) FROM t WHERE name = 'n' || 3 AND id > 100;
SELECT count(*) FROM t WHERE name = 'nope';
BEGIN;
UPDATE t SET name = 'n3' WHERE id % 10 = 1;
SELECT group_concat(id) FROM t WHERE name = 'n3';
SELECT group_concat(id) FROM t WHERE name = 'n3';
ROLLBACK;
SELECT group_concat(id) FROM t WHERE name = 'n3';
DELETE FROM t WHERE id % 4 = 0;
SELECT group_concat(id) FROM t WHERE name = 'n3';
SELECT group_concat(id) FROM t WHERE name = 'n3';
INSERT INTO t (name, val, n) VALUES ('n3', 3, 7);
SELECT group_concat(id) FROM t WHERE name = 'n3';
SELECT count(*), sum(id) FROM t WHERE n = 7;
SELECT group_concat(id) FROM t WHERE n = 7;
INSERT OR REPLACE INTO t (id, name, u) VALUES (5, 'n3', 'u5');
SELECT count(*), sum(id) FROM t WHERE name = 'n3';
SELECT group_concat(id) FROM t WHERE name = 'n3';
DROP INDEX t_val;
DROP INDEX t_n;
CREATE INDEX t_n1 ON t (n);
ALTER TABLE t DROP COLUMN val;
SELECT group_concat(id) FROM t WHERE n = 7;
SELECT group_concat(id) FROM t WHERE n = 7;
