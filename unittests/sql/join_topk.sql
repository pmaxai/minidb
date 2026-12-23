-- ORDER BY an indexed column of a join's outermost table with a LIMIT: the index is walked (5000 rows).
CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, vip INT);
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, day INT, kind TEXT);
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 60) INSERT INTO c SELECT v, 'n' || v, v % 7 = 0 FROM g;
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 5000) INSERT INTO o SELECT v, v * 7919 % 62, CASE WHEN v % 400 = 0 THEN NULL ELSE v * 31 % 900 END, 'k' || v % 11 FROM g;
CREATE INDEX o_day ON o (day);
SELECT o.id, o.day, c.name FROM o JOIN c ON c.id = o.cust ORDER BY o.day DESC LIMIT 5;
SELECT o.id, o.day, c.name FROM o LEFT JOIN c ON c.id = o.cust ORDER BY o.day LIMIT 5 OFFSET 11;
SELECT o.id, o.day, c.name FROM o JOIN c ON c.id = o.cust ORDER BY o.day DESC, c.name LIMIT 5;
SELECT o.id, o.day, c.name FROM o JOIN c ON c.id = o.cust WHERE c.vip AND o.kind = 'k3' ORDER BY o.day DESC LIMIT 5;
SELECT o.id, o.day, c.name FROM o JOIN c ON c.id = o.cust WHERE o.day BETWEEN 100 AND 700 ORDER BY o.day DESC LIMIT 5;
SELECT o.id, o.day, c.name FROM o JOIN c ON c.id = o.cust WHERE o.kind = 'none' ORDER BY o.day LIMIT 5;
SELECT o.id, o.day, c.name FROM o JOIN c ON c.id = o.cust ORDER BY o.day NULLS LAST LIMIT 3;
EXPLAIN QUERY PLAN SELECT o.id, o.day, c.name FROM o JOIN c ON c.id = o.cust ORDER BY o.day DESC, c.name LIMIT 5;
