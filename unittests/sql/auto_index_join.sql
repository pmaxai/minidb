-- Joins on unindexed columns of stored tables get an automatic index (as
-- SQLite's transient automatic indexes), also for keys that are
-- expressions of earlier tables; answers equal to sqlite3.
CREATE TABLE a (id INTEGER PRIMARY KEY, k INTEGER, v TEXT);
CREATE TABLE b (id INTEGER PRIMARY KEY, k INTEGER, w TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 600) INSERT INTO a SELECT i, i * 7 % 600, 'v' || i FROM n;
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 600) INSERT INTO b SELECT i, i * 13 % 600, 'w' || i FROM n;
INSERT INTO b VALUES (601, '5', 'text five'), (602, 5.0, 'real five'), (603, NULL, 'null');
SELECT count(*), sum(a.id), sum(b.id) FROM a JOIN b ON a.k = b.k;
SELECT count(*) FROM a LEFT JOIN b ON b.k = a.k + 1 WHERE b.id IS NULL;
SELECT a.id, b.id FROM a JOIN b ON b.k = a.k WHERE a.k = 5 ORDER BY b.id;
SELECT count(*) FROM a JOIN b ON b.w = 'w' || a.id;
ALTER TABLE b DROP COLUMN w;
SELECT count(*) FROM a JOIN b ON b.k = a.k;
SELECT count(*) FROM a WHERE a.id < (SELECT max(b.id) FROM b WHERE b.k = a.k);
SELECT count(*) FROM a WHERE EXISTS (SELECT 1 FROM b WHERE b.k = a.k + 1);
SELECT a.id, (SELECT count(*) FROM b WHERE b.k = a.k) FROM a WHERE a.id IN (5, 7, 600);
