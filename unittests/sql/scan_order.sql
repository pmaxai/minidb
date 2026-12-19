-- scans return rowid order after smaller explicit rowids, OR REPLACE and
-- UPDATE of the rowid (SET rowid/oid); GROUP BY output in key order
CREATE TABLE t (id INTEGER PRIMARY KEY, n TEXT);
INSERT INTO t VALUES (5,'e'),(2,'b'),(9,'i');
SELECT group_concat(n) FROM t;
SELECT * FROM t LIMIT 2;
INSERT OR REPLACE INTO t VALUES (2,'B');
SELECT group_concat(n) FROM t;
CREATE TABLE u (a, b);
INSERT INTO u(rowid, a) VALUES (3,'c'),(1,'a');
SELECT group_concat(a) FROM u;
UPDATE u SET rowid = 10 WHERE a = 'a';
UPDATE u SET oid = '7' WHERE a = 'c';
SELECT rowid, a FROM u;
UPDATE u SET rowid = NULL;
UPDATE u SET rowid = 7 WHERE a = 'a';
CREATE TABLE g (k TEXT, v INT);
INSERT INTO g VALUES ('b',1),('a',2),(NULL,5),('c',3),('a',4),(2,0);
SELECT k, sum(v) FROM g GROUP BY k;
SELECT k, sum(v) FROM g GROUP BY k LIMIT 2;
