-- UPDATE whose SET subqueries read the table being updated: each row's
-- new values see the rows updated before it (SQLite), in the scan's order
-- (one pass: an index's order) or in rowid order (two passes: the scan's
-- index holds a changed column, WHERE has a subquery, OR REPLACE, rowid).
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b INT, c INT, mark INT);
CREATE INDEX t_a ON t (a);
INSERT INTO t VALUES (1, 9, 1, 1, NULL), (2, 8, 2, 2, NULL), (3, 7, 0, 3, NULL), (4, 6, 1, 4, NULL), (5, 5, 2, 5, NULL), (6, 4, 0, 6, NULL);
UPDATE t SET mark = (SELECT count(*) FROM t AS u WHERE u.mark IS NOT NULL AND u.id <> t.id) WHERE a > 0;
SELECT id, mark FROM t ORDER BY mark, id;
UPDATE t SET mark = NULL;
UPDATE t SET mark = (SELECT count(*) FROM t AS u WHERE u.mark IS NOT NULL AND u.id <> t.id), a = a WHERE a > 0;
SELECT id, mark FROM t ORDER BY mark, id;
UPDATE t SET mark = NULL;
UPDATE t SET mark = (SELECT count(*) FROM t AS u WHERE u.mark IS NOT NULL AND u.id <> t.id) WHERE a > (SELECT 0);
SELECT id, mark FROM t ORDER BY mark, id;
UPDATE t SET mark = NULL;
UPDATE t SET mark = (SELECT count(*) FROM t AS u WHERE u.mark IS NOT NULL AND u.id <> t.id) WHERE a IN (5, 7, 9);
SELECT id, mark FROM t ORDER BY mark, id;
UPDATE t SET c = c + (SELECT count(*) FROM t AS u WHERE u.c < t.c);
SELECT id, c FROM t ORDER BY id;
UPDATE t SET b = (SELECT max(b) FROM t AS u WHERE u.id < t.id) WHERE id > 1;
SELECT id, b FROM t ORDER BY id;
UPDATE t SET a = (SELECT a FROM t AS u WHERE u.id = t.id + 1);
SELECT id, a FROM t ORDER BY id;
