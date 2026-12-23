-- Each row of an upsert took memory for every row of the table: 2000 rows
-- into 100,000 ran out of a statement's memory (rowflags.c since).
CREATE TABLE k(id INTEGER PRIMARY KEY, name TEXT UNIQUE, n INT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i < 100000) INSERT INTO k SELECT i, 'name '||i, i%7 FROM n;
INSERT INTO k(name, n) SELECT 'name '||(id*60), 100 FROM k WHERE id <= 2000 ON CONFLICT(name) DO UPDATE SET n = k.n + excluded.n;
SELECT count(*), sum(n), max(id) FROM k;
SELECT * FROM k WHERE id % 13000 = 60 OR id > 100000 AND id % 100 = 0;
INSERT INTO k(name, n) SELECT 'name '||(id*50), 1 FROM k WHERE id <= 2000 ON CONFLICT DO NOTHING;
UPDATE OR REPLACE k SET name = 'name '||(id+1) WHERE id IN (5, 6, 7, 90000);
DELETE FROM k WHERE name LIKE 'name 9999%';
SELECT count(*), sum(n), max(id) FROM k;
