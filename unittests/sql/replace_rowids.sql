-- The rowid that a row gets while the ones before it in the same statement
-- replace others: one more than the largest that is left. Checked against
-- SQLite.
CREATE TABLE kv (k TEXT UNIQUE, v INT);
INSERT INTO kv WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 300) SELECT 'a longer key ' || i, i FROM c;
INSERT OR REPLACE INTO kv SELECT k, v + 1000 FROM kv ORDER BY v DESC LIMIT 200;
SELECT count(*), min(rowid), max(rowid), sum(rowid * (v % 17)) FROM kv;
INSERT OR REPLACE INTO kv SELECT 'a longer key ' || (v % 7), v FROM kv ORDER BY v;
SELECT count(*), min(rowid), max(rowid), sum(rowid * (v % 17)) FROM kv;
INSERT OR REPLACE INTO kv (rowid, k, v) SELECT 900 - v % 50, 'k' || (v % 40), v FROM kv ORDER BY rowid;
INSERT OR REPLACE INTO kv SELECT CASE v % 3 WHEN 0 THEN 'k' || (v % 40) ELSE k END, -v FROM kv ORDER BY rowid DESC;
SELECT count(*), min(rowid), max(rowid), sum(rowid * (abs(v) % 17)) FROM kv;
DELETE FROM kv;
INSERT OR REPLACE INTO kv WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 500) SELECT 'same', i FROM c;
INSERT OR REPLACE INTO kv WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 90) SELECT iif(i % 2, 'same', 'other ' || i), i FROM c;
SELECT rowid, * FROM kv WHERE k = 'same' OR rowid > 44 ORDER BY rowid;
CREATE UNIQUE INDEX kv_v ON kv (v);
INSERT OR IGNORE INTO kv WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 200) SELECT 'other ' || (i % 100), i * 3 % 250 FROM c;
SELECT count(*), max(rowid), sum(rowid * v) FROM kv;
INSERT OR REPLACE INTO kv WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 200) SELECT 'other ' || (i % 100), i * 3 % 250 FROM c;
SELECT count(*), max(rowid), sum(rowid * v) FROM kv;
