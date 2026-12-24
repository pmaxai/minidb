-- TEMP tables, views and triggers (temp.c): expected as sqlite3 3.55.0 has it, but for hints and vector indexes
CREATE TABLE a(id INTEGER PRIMARY KEY, x);
CREATE TEMP TABLE b(id INTEGER PRIMARY KEY AUTOINCREMENT, y, v VECTOR(2));
CREATE VECTOR INDEX bv ON b (v) METRIC l2;
INSERT INTO b(y, v) VALUES (2, '[1,2]');
SELECT seq, name FROM pragma_database_list;
-- on a stored table: the session's own, the oldest first, before the table's
CREATE TEMP TRIGGER ta AFTER INSERT ON a BEGIN INSERT INTO b(y) VALUES (new.x); END;
CREATE TRIGGER temp.tb AFTER INSERT ON main.a BEGIN INSERT INTO b(y) SELECT 'second ' || new.x; END;
CREATE TEMP TRIGGER main.tc AFTER INSERT ON a BEGIN SELECT 1; END;
CREATE TRIGGER main.tc AFTER INSERT ON b BEGIN SELECT 1; END;
CREATE TRIGGER td AFTER INSERT ON b WHEN new.y = 100 BEGIN DELETE FROM b WHERE y = 3; END;
INSERT INTO a(x) VALUES (3), (100);
SELECT id, y FROM b;
-- stored triggers and views do not see them
CREATE TRIGGER te AFTER INSERT ON a BEGIN INSERT INTO b(y) VALUES (1); END;
INSERT INTO a(x) VALUES (4);
DROP TRIGGER te;
CREATE VIEW v AS SELECT * FROM b;
SELECT * FROM v;
SELECT * FROM a WHERE x IN (SELECT y FROM v);
DROP VIEW v;
CREATE TEMP VIEW main.v AS SELECT * FROM b;
CREATE TEMP VIEW IF NOT EXISTS v(k) AS SELECT y FROM b;
SELECT k FROM temp.v;
SELECT * FROM main.v;
DROP VIEW main.v;
-- what is there
SELECT type, name, tbl_name, sql FROM sqlite_schema;
SELECT type, name, tbl_name, sql FROM sqlite_temp_schema;
SELECT count(*) FROM temp.sqlite_master;
SELECT * FROM main.sqlite_temp_schema;
SELECT schema, name, type FROM pragma_table_list;
PRAGMA main.table_info(b);
PRAGMA temp.table_info(b);
PRAGMA nosuch.table_info(b);
-- transactions
BEGIN;
DROP TRIGGER ta;
SAVEPOINT s;
DROP TRIGGER temp.tb;
INSERT INTO a(x) VALUES (5);
ROLLBACK TO s;
INSERT INTO a(x) VALUES (6);
SELECT y FROM b WHERE id > 5;
ROLLBACK;
INSERT INTO a(x) VALUES (7);
SELECT y FROM b WHERE id > 5;
SELECT id FROM b WHERE v IS NOT NULL ORDER BY vec_distance_l2(v, '[0,0]') LIMIT 1;
-- names
ALTER TABLE a RENAME TO aa;
SELECT name, tbl_name, sql FROM sqlite_temp_schema WHERE type = 'trigger' AND tbl_name <> 'b';
INSERT INTO aa(x) VALUES (8);
SELECT count(*) FROM b;
CREATE INDEX main.i ON b(y);
CREATE INDEX temp.i ON b(y);
DROP INDEX main.i;
DROP INDEX temp.i;
DROP TRIGGER main.ta;
DROP TABLE main.b;
-- a table takes its triggers along
DROP TABLE aa;
SELECT name FROM sqlite_temp_schema;
CREATE TABLE aa(x);
INSERT INTO aa VALUES (1);
SELECT count(*) FROM b;
DROP TABLE b;
SELECT seq, name FROM pragma_database_list;
