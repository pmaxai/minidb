-- What a table's record in the file has to say of indexes, keys and constraints (catrec.c).
CREATE TABLE one(a);
CREATE INDEX one_i ON one(a, a DESC, a COLLATE NOCASE);
INSERT INTO one VALUES ('b'), ('a'), ('B'), (NULL), (2);
CREATE TABLE t(b, c, x);
CREATE UNIQUE INDEX t_x ON t(x DESC, x);
INSERT INTO t VALUES (1, 2, 3), (4, 5, 6);
-- process: an index with more columns than its table
SELECT a FROM one ORDER BY a, a COLLATE NOCASE;
ALTER TABLE t DROP COLUMN b;
ALTER TABLE t DROP COLUMN c;
-- process
SELECT x FROM t WHERE x > 2 ORDER BY x DESC;
INSERT INTO t VALUES (6);
INSERT INTO t VALUES (7);
PRAGMA index_xinfo(t_x);
PRAGMA integrity_check;
-- process
SELECT x FROM t;
SELECT name, sql FROM sqlite_schema ORDER BY name;
