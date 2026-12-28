-- rows with and without a partner in another table, more than 4,096 of them (colset.c, textset.c, antijoin.c)
CREATE TABLE a (id INTEGER PRIMARY KEY, k INT, t TEXT);
CREATE TABLE b (id INTEGER PRIMARY KEY, aid INT, t TEXT, x INT);
WITH RECURSIVE n(i) AS (VALUES (1) UNION ALL SELECT i + 1 FROM n WHERE i < 6000) INSERT INTO a SELECT i, i % 7, 'somebody.with.a.long.name.' || (i % 5000) FROM n;
WITH RECURSIVE n(i) AS (VALUES (1) UNION ALL SELECT i + 1 FROM n WHERE i < 9000) INSERT INTO b SELECT i, i * 62 % 7000, 'somebody.with.a.long.name.' || (i * 14 % 6100), i % 10 FROM n;
SELECT count(*), sum(id) FROM a WHERE NOT EXISTS (SELECT 1 FROM b WHERE b.aid = a.id);
SELECT count(*), sum(id) FROM a WHERE id NOT IN (SELECT aid FROM b WHERE x = 3);
SELECT count(*), sum(a.id) FROM a LEFT JOIN b ON b.aid = a.id AND b.x < 5 WHERE b.id IS NULL;
SELECT count(*), sum(id) FROM a WHERE t IN (SELECT t FROM b);
SELECT count(*), sum(id) FROM a WHERE t NOT IN (SELECT t FROM b WHERE x IN (1, 2));
SELECT count(*), sum(id) FROM a WHERE NOT EXISTS (SELECT 1 FROM b WHERE b.t = a.t LIMIT 1) AND k = 3;
SELECT count(*), sum(id) FROM a WHERE (SELECT count(*) FROM b WHERE b.aid = a.id) = 0 OR k = 1;
SELECT count(*), sum(id) FROM a WHERE (SELECT count(*) FROM b WHERE b.aid = a.id AND b.x > 4) > 1;
-- a row alone, and names of a query that is folded into the one around it
WITH z(c, d) AS (SELECT a.id, a.k FROM a LEFT JOIN b ON b.aid = a.id WHERE b.id IS NULL) SELECT DISTINCT c FROM z WHERE c IS 6 ORDER BY 1 LIMIT 7;
WITH z(c, d) AS (SELECT a.id, a.k FROM a LEFT JOIN b ON b.aid = a.id AND b.x = 7 WHERE b.id IS NULL) SELECT d, count(*) FROM z WHERE c BETWEEN 50 AND 80 GROUP BY d ORDER BY d;
SELECT a.rowid AS r, a.k FROM a LEFT JOIN b ON b.aid = a.id WHERE b.id IS NULL ORDER BY r LIMIT 3;
SELECT a.k, b.t, count(*) FROM a LEFT JOIN b ON b.aid = a.id WHERE b.id IS NULL GROUP BY a.k, b.t ORDER BY 1 LIMIT 3;
-- changes in between
INSERT INTO b (aid, t, x) VALUES (6, 'somebody.with.a.long.name.6', 3), (NULL, NULL, 3);
SELECT count(*), sum(id) FROM a WHERE NOT EXISTS (SELECT 1 FROM b WHERE b.aid = a.id);
SELECT count(*) FROM a WHERE id NOT IN (SELECT aid FROM b);
SELECT count(*) FROM a WHERE t NOT IN (SELECT t FROM b);
DELETE FROM a WHERE id NOT IN (SELECT aid FROM b WHERE aid IS NOT NULL);
SELECT count(*), sum(id) FROM a;
