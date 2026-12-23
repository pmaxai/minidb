-- Conditions of a join tested as soon as their tables have a row (joinearly.c): WHERE and inner ON terms on earlier tables, a LEFT JOIN's ON terms on the tables before it, terms with subqueries once they are known, own terms of a table scanned again and again; an error is reported only for a row that gets that far.
CREATE TABLE a (id INTEGER PRIMARY KEY, x INT, s TEXT);
CREATE TABLE b (id INTEGER PRIMARY KEY, y INT, s TEXT);
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 200) INSERT INTO a SELECT v, nullif(v * 7 % 13, 5), 'w' || v % 11 FROM g;
INSERT INTO b SELECT id, x + 1, s FROM a WHERE id <= 120;
SELECT count(*), sum(a.id), sum(b.id) FROM a JOIN b ON b.id <> a.id WHERE a.id % 50 = 3 AND b.s LIKE '%1%';
SELECT count(*), sum(b.id) FROM a, b WHERE a.s IN ('w3', 'w4') AND a.x = 2 AND b.y + a.x > 9;
SELECT a.id, count(b.id), sum(b.id) FROM a LEFT JOIN b ON a.x > 8 AND b.id > a.id AND b.id % 40 = 0 WHERE a.id < 8 GROUP BY a.id ORDER BY a.id;
SELECT count(*), count(b.id) FROM a LEFT JOIN b ON a.id < 0 AND b.id <> a.id WHERE coalesce(b.y, 3) = 3;
SELECT count(*), count(b.id) FROM a LEFT JOIN b ON a.id < 0 AND b.id <> a.id WHERE coalesce(b.y, 3) = 5;
SELECT a.id, b.id, c.id FROM a LEFT JOIN b ON b.id = a.id + 115 JOIN a c ON b.id IS NULL AND c.id > a.id + 192 ORDER BY a.id DESC, c.id LIMIT 3;
SELECT count(*), sum(a.id), sum(b.id) FROM a JOIN b ON b.id <> a.id WHERE (SELECT count(*) FROM b z WHERE z.y = a.x) > 9;
SELECT count(*), sum(a.id), sum(b.id) FROM a, b WHERE a.x = (SELECT min(z.x) FROM a z WHERE z.id > a.id) AND NOT EXISTS (SELECT 1 FROM b z WHERE z.s = a.s AND z.y > 11);
SELECT count(*), sum(a.id) FROM a, b WHERE a.id IN (SELECT y FROM b WHERE id > 50) AND b.id < a.id + 3;
SELECT count(*), count(a.id), count(b.id) FROM a RIGHT JOIN b ON a.x > 11 AND b.id > a.id WHERE a.x IS NULL OR a.id % 3 = 0;
SELECT count(*) FROM a, b WHERE a.id > 500 AND abs(-9223372036854775807 - a.id) > b.id;
SELECT count(*) FROM a, b WHERE b.id > 500 AND abs(-9223372036854775807 - a.id) > 0;
SELECT count(*) FROM a, b WHERE abs(-9223372036854775807 - a.id) > 0;
