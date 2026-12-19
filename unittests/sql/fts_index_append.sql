-- The posting + forward index follows appends, deletes, updates,
-- transactions and rowid reuse (results equal to sqlite3's FTS5).
CREATE VIRTUAL TABLE t USING fts5(a, b);
INSERT INTO t (rowid, a, b) VALUES (1, 'red apple', 'green pear'), (2, 'blue sky', 'red sun');
SELECT rowid, rank FROM t WHERE t MATCH 'red' ORDER BY rank, rowid;
INSERT INTO t (rowid, a, b) VALUES (3, 'red red red', NULL);
SELECT rowid, rank FROM t WHERE t MATCH 'red' ORDER BY rank, rowid;
SELECT rowid FROM t WHERE t MATCH 're*' ORDER BY rowid;
DELETE FROM t WHERE rowid = 3;
INSERT INTO t (rowid, a, b) VALUES (3, 'yellow', 'apple pie');
SELECT rowid, rank FROM t WHERE t MATCH 'red' ORDER BY rank, rowid;
SELECT rowid, rank FROM t WHERE t MATCH 'apple' ORDER BY rank, rowid;
UPDATE t SET a = 'red red' WHERE rowid = 2;
SELECT rowid, rank FROM t WHERE t MATCH 'red' ORDER BY rank, rowid;
SELECT rowid FROM t WHERE t MATCH 'blue' ORDER BY rowid;
BEGIN;
INSERT INTO t (rowid, a, b) VALUES (4, 'blue red', 'sky');
SELECT rowid, rank FROM t WHERE t MATCH 'red OR sky' ORDER BY rank, rowid;
ROLLBACK;
SELECT rowid, rank FROM t WHERE t MATCH 'red OR sky' ORDER BY rank, rowid;
INSERT INTO t (a, b) VALUES ('newword', 'red'), (42, 'x 7');
SELECT rowid, rank FROM t WHERE t MATCH 'newword OR red' ORDER BY rank, rowid;
SELECT rowid FROM t WHERE t MATCH '42 OR 7' ORDER BY rowid;
SELECT rowid FROM t WHERE t MATCH 'new*' ORDER BY rowid;
SELECT rowid FROM t WHERE t MATCH '"red red"' ORDER BY rowid;
DELETE FROM t;
SELECT count(*) FROM t WHERE t MATCH 'red';
INSERT INTO t (a, b) VALUES ('red', 'red');
SELECT rowid, rank FROM t WHERE t MATCH 'red' ORDER BY rank, rowid;
