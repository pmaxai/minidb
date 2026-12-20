-- The next rowid is the largest rowid in the table at that moment + 1 (1
-- in an empty table), as SQLite: negative largest rowids, a table emptied
-- by DELETE, an explicit negative rowid before NULL ones in one INSERT,
-- and an OR REPLACE whose earlier row deleted the row with the largest
-- rowid (later rows of the statement no longer count it).
CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT UNIQUE);
INSERT INTO t VALUES (-1, 'x');
INSERT INTO t (a) VALUES ('y');
INSERT INTO t (a) VALUES ('z');
SELECT * FROM t ORDER BY id;
DELETE FROM t;
INSERT INTO t (a) VALUES ('w');
INSERT INTO t VALUES (-3, 'v');
DELETE FROM t WHERE id = 1;
INSERT INTO t (a) VALUES ('u');
SELECT * FROM t ORDER BY id;
DELETE FROM t;
INSERT INTO t VALUES (-7, 'p'), (NULL, 'q'), (NULL, 'r');
SELECT * FROM t ORDER BY id;
INSERT INTO t VALUES (10, 's');
INSERT OR REPLACE INTO t VALUES (NULL, 's'), (NULL, 't');
SELECT * FROM t ORDER BY id;
INSERT OR IGNORE INTO t VALUES (NULL, 's'), (NULL, 'n');
SELECT * FROM t ORDER BY id;
CREATE TABLE u (a TEXT UNIQUE);
INSERT INTO u VALUES ('a'), ('b');
INSERT OR REPLACE INTO u VALUES ('b'), ('c');
SELECT rowid, a FROM u ORDER BY rowid;
