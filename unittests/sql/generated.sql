-- Generated columns (STORED and VIRTUAL, both stored): computed on INSERT,
-- recomputed on UPDATE when a column they read changes, generated_column
-- on direct writes, ADD COLUMN (VIRTUAL only), RENAME/DROP COLUMN.
-- Checked against SQLite 3.53.
CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT, c INTEGER GENERATED ALWAYS AS (a * 2) STORED, d TEXT AS (upper(b) || c));
INSERT INTO t (a, b) VALUES (1, 'x'), (2, 'y');
INSERT INTO t VALUES (NULL, 3, 'z');
INSERT INTO t VALUES (NULL, 3, 'z', 4);
INSERT INTO t (a, c) VALUES (1, 2);
SELECT * FROM t;
UPDATE t SET a = 10 WHERE id = 1;
UPDATE t SET b = 'w' WHERE id = 2;
UPDATE t SET c = 5;
SELECT * FROM t;
CREATE TABLE g (x, y AS (x + 1) VIRTUAL, z GENERATED ALWAYS AS (y * 10));
INSERT INTO g VALUES (1), (NULL);
SELECT * FROM g;
CREATE TABLE bad (x, y AS (x) DEFAULT 3);
CREATE TABLE t2 (a INTEGER, b AS (a + 1), c TEXT);
INSERT INTO t2 (a, c) VALUES (1, 'p'), (5, 'q');
ALTER TABLE t2 ADD COLUMN d AS (a * 10);
ALTER TABLE t2 ADD COLUMN e AS (a * 10) STORED;
SELECT * FROM t2;
ALTER TABLE t2 RENAME COLUMN a TO z;
INSERT INTO t2 (z, c) VALUES (7, 'r');
SELECT * FROM t2;
ALTER TABLE t2 DROP COLUMN z;
ALTER TABLE t2 DROP COLUMN c;
SELECT * FROM t2;
ALTER TABLE t2 DROP COLUMN b;
SELECT * FROM t2;
