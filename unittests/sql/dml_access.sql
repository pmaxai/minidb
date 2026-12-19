-- UPDATE/DELETE find their rows through the scan's access path (rowid,
-- column index, ranges) instead of testing every row; results as SQLite.
CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT);
CREATE INDEX t_a ON t(a);
INSERT INTO t VALUES (1, 1, 'b1'),(2, 2, 'b2'),(3, 3, 'b0'),(4, 4, 'b1'),(5, 5, 'b2'),(6, 6, 'b0'),(7, 0, 'b1'),(8, 1, 'b2'),(9, 2, 'b0'),(10, 3, 'b1'),(11, 4, 'b2'),(12, 5, 'b0'),(13, 6, 'b1'),(14, 0, 'b2'),(15, 1, 'b0'),(16, 2, 'b1'),(17, 3, 'b2'),(18, 4, 'b0'),(19, 5, 'b1'),(20, 6, 'b2'),(21, 0, 'b0'),(22, 1, 'b1'),(23, 2, 'b2'),(24, 3, 'b0'),(25, 4, 'b1'),(26, 5, 'b2'),(27, 6, 'b0'),(28, 0, 'b1'),(29, 1, 'b2'),(30, 2, 'b0'),(31, 3, 'b1'),(32, 4, 'b2'),(33, 5, 'b0'),(34, 6, 'b1'),(35, 0, 'b2'),(36, 1, 'b0'),(37, 2, 'b1'),(38, 3, 'b2'),(39, 4, 'b0'),(40, 5, 'b1');
UPDATE t SET b = 'pk' WHERE id = 5;
UPDATE t SET b = 'none' WHERE id = 99;
UPDATE t SET a = a + 10 WHERE a = 3;
SELECT a, a = 3, count(*) FROM t WHERE a = 3 OR a = 13 GROUP BY a;
DELETE FROM t WHERE id BETWEEN 10 AND 14;
DELETE FROM t WHERE a = 13 AND id > 30;
UPDATE t SET a = '4' WHERE a = '5';
SELECT id, a, b FROM t WHERE id IN (5, 10, 15, 24, 31, 38) OR a = 4 ORDER BY id;
BEGIN;
DELETE FROM t WHERE a = 4;
UPDATE t SET id = id + 100 WHERE id < 3;
SELECT count(*), min(id), max(id) FROM t;
ROLLBACK;
SELECT count(*), sum(a), group_concat(id) FROM (SELECT id, a FROM t ORDER BY id);
