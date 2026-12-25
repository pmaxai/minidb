-- Changes of WITHOUT ROWID tables that the process has not read (more than 4096 rows)
CREATE TABLE kv(ns TEXT, k TEXT, v TEXT, n INT UNIQUE, PRIMARY KEY(ns, k)) WITHOUT ROWID;
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 6000) INSERT INTO kv SELECT 'n' || (x % 50), 'key' || x, 'value ' || x, x FROM s;
CREATE TABLE r(sensor INT, ts INT, v REAL, PRIMARY KEY(sensor DESC, ts)) WITHOUT ROWID;
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 6000) INSERT INTO r SELECT x % 20, x, x / 4.0 FROM s;
CREATE TABLE member(who INT REFERENCES person(id) ON DELETE CASCADE ON UPDATE CASCADE, grp INT, PRIMARY KEY(who, grp)) WITHOUT ROWID;
CREATE TABLE person(id INTEGER PRIMARY KEY, name TEXT);
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 5000) INSERT INTO person SELECT x, 'p' || x FROM s;
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 9000) INSERT INTO member SELECT x % 5000 + 1, x / 5000 FROM s;
-- process: rows between others, before all, behind all
INSERT INTO kv VALUES ('n7', 'key1', 'between', 10001), ('n7', 'key10', 'between', 10002), ('a', 'first', 'before', 10003), ('z', 'last', 'behind', 10004);
INSERT INTO r VALUES (20, 1, 0.5), (-1, 1, 0.5), (7, 0, 1.5), (7, 8, 2.5);
SELECT * FROM kv WHERE n > 10000 ORDER BY ns, k;
SELECT * FROM r WHERE sensor = 7 LIMIT 4;
SELECT * FROM r LIMIT 2;
-- process: keys that are there
INSERT INTO kv VALUES ('n7', 'key57', 'again', 20000);
INSERT INTO kv VALUES ('n7', 'new', 'again', 57);
INSERT OR IGNORE INTO kv VALUES ('n7', 'key57', 'again', 20000), ('n7', 'key57x', 'fresh', 20001);
INSERT OR REPLACE INTO kv VALUES ('n7', 'key57', 'replaced', 20002), ('n8', 'other', 'replaces two', 58);
INSERT INTO kv VALUES ('n9', 'key59', 'up', 1), ('n9', 'key59y', 'in', 20003) ON CONFLICT(ns, k) DO UPDATE SET v = excluded.v || kv.v;
UPDATE kv SET v = 'set', n = 20004 WHERE ns = 'n3' AND k = 'key3';
UPDATE kv SET n = 20004 WHERE ns = 'n3' AND k = 'key53';
DELETE FROM kv WHERE ns = 'n4' AND k < 'key2';
DELETE FROM r WHERE sensor = 3 AND ts BETWEEN 100 AND 5000;
SELECT ns, k, v, n FROM kv WHERE n > 20000 OR n IN (57, 58, 59) ORDER BY ns, k;
SELECT count(*), sum(n), min(k), max(k) FROM kv WHERE ns = 'n4';
-- process: in a transaction, many rows between two; the key of rows changes
BEGIN;
INSERT INTO r VALUES (5, 5, 0), (5, 10, 1);
DELETE FROM r WHERE sensor = 5 AND ts < 1000;
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 40) INSERT INTO r SELECT 5, 1000 - x, x FROM s;
INSERT INTO r SELECT 5, 900 - ts, 0 FROM r WHERE sensor = 5 AND ts < 1000;
SELECT count(*), min(ts), max(ts) FROM r WHERE sensor = 5;
UPDATE r SET ts = ts + 100000 WHERE sensor = 6 AND ts < 100;
COMMIT;
SELECT ts, v FROM r WHERE sensor = 5 LIMIT 5;
SELECT ts, v FROM r WHERE sensor = 6 ORDER BY ts DESC LIMIT 6;
PRAGMA integrity_check;
-- process: actions of foreign keys
PRAGMA foreign_keys = ON;
DELETE FROM person WHERE id = 77;
UPDATE person SET id = 7000 WHERE id = 78;
INSERT INTO member VALUES (7000, 0);
INSERT INTO member VALUES (77, 5);
SELECT * FROM member WHERE who BETWEEN 76 AND 79 OR who > 5000;
-- process: triggers while the keys of rows change
CREATE TABLE log(what TEXT);
CREATE TRIGGER r_up AFTER UPDATE ON r BEGIN INSERT INTO log VALUES (old.ts || '>' || new.ts); END;
CREATE TRIGGER kv_in AFTER INSERT ON kv BEGIN INSERT OR IGNORE INTO kv VALUES (new.ns, new.k || '+', 'by trigger', NULL); END;
-- process
UPDATE r SET ts = -ts WHERE sensor = 9;
INSERT INTO kv VALUES ('n7', 'key57a', 'x', NULL);
SELECT count(*), min(what), max(what) FROM log;
SELECT count(*), min(ts), max(ts), sum(ts) FROM r WHERE sensor = 9;
SELECT k, v FROM kv WHERE ns = 'n7' AND k > 'key57' LIMIT 5;
PRAGMA integrity_check;
