-- A column index with rows deleted (kept as pending, taken out at the next
-- lookup), then made again after a larger change: the rebuilt index must
-- forget the pending rows (it once took them out a second time).
CREATE TABLE t (id INTEGER PRIMARY KEY, a, b INTEGER, c REAL);
CREATE INDEX t_a ON t (a);
CREATE INDEX t_bc ON t (b, c);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 5000) INSERT INTO t (a, b, c) SELECT i % 41, i % 37, i % 43 FROM n;
SELECT count(*) FROM t;
SELECT count(*) FROM t WHERE a = 31;
SELECT count(*) FROM t WHERE a = 30;
DELETE FROM t WHERE b = 23 AND c > 36;
INSERT INTO t (a, b, c) VALUES (2, 5, 21);
DELETE FROM t WHERE b = 30 AND c > 24;
SELECT count(*) FROM t WHERE a = 1;
SELECT count(*), sum(id) FROM t WHERE a = 35;
SELECT count(*), sum(id) FROM t WHERE a IN (NULL, 35, 40);
SELECT count(*), sum(id) FROM t WHERE a IN (35, 40);
DELETE FROM t WHERE id BETWEEN 100 AND 180;
SELECT count(*), sum(id) FROM t WHERE a = 7;
DELETE FROM t WHERE a = 7;
SELECT count(*), sum(id) FROM t WHERE a = 7;
SELECT count(*), sum(id) FROM t WHERE a IN (6, 8);
INSERT INTO t (a, b, c) VALUES (7, 1, 1);
DELETE FROM t WHERE id = 4000;
SELECT count(*), sum(id) FROM t WHERE a = 7;
SELECT count(*), sum(id) FROM t WHERE a IN (6, 7, 8, 23);
SELECT count(*), sum(id) FROM t WHERE b = 22 AND c > 10;
