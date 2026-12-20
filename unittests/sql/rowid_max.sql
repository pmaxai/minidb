-- When the largest rowid is 9223372036854775807, SQLite picks free
-- random positive rowids for new rows (it used to fail with "no free rowid").
CREATE TABLE t (id INTEGER PRIMARY KEY, v TEXT);
INSERT INTO t VALUES (9223372036854775807, 'max');
INSERT INTO t (v) VALUES ('a'), ('b');
SELECT count(*), count(DISTINCT id), min(id) > 0 FROM t;
INSERT OR REPLACE INTO t (v) VALUES ('c');
SELECT count(*), count(DISTINCT id) FROM t;
CREATE TABLE u (v TEXT);
INSERT INTO u (rowid, v) VALUES (9223372036854775807, 'max');
INSERT INTO u VALUES ('c');
SELECT count(*), count(DISTINCT rowid), min(rowid) > 0 FROM u;
SELECT v FROM u ORDER BY rowid DESC LIMIT 1;
DELETE FROM u WHERE v = 'max';
INSERT INTO u VALUES ('d');
SELECT count(*), count(DISTINCT rowid) FROM u;
