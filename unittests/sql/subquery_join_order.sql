-- Joins with stored subqueries loop as SQLite does, which takes GROUP BY for 100 rows, DISTINCT for an eighth, LIMIT n for n, VALUES for their number, UNION for the sum of both sides (joincost.c access_expected).
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, day TEXT, amount REAL, qty INT);
CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, city TEXT);
CREATE INDEX o_cust ON o (cust);
CREATE INDEX c_city ON c (city);
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 300) INSERT INTO o SELECT v, v * 7 % 50, 'd' || v % 9, v % 7, v % 11 FROM g;
INSERT INTO c SELECT id, 'n' || id, 'a' || id % 5 FROM o WHERE id < 60;
SELECT o.id, x.n FROM o JOIN (SELECT cust, max(amount) AS n FROM o WHERE cust < 9 GROUP BY cust) x ON x.cust = o.cust AND x.n = o.amount;
SELECT o.id, x.n FROM o JOIN (SELECT DISTINCT cust, qty AS n FROM o WHERE id < 5) x ON x.cust = o.cust AND x.n = o.qty LIMIT 5;
SELECT o.id, x.id FROM o JOIN (SELECT id, qty AS n FROM o ORDER BY amount, id LIMIT 5) x ON o.qty > x.n LIMIT 5;
SELECT c.id, x.cust FROM c JOIN (SELECT DISTINCT cust FROM o WHERE id < 9) x ON c.id = x.cust WHERE c.city = 'a2';
SELECT o.id, x.a FROM o JOIN (SELECT 3 AS a, 4 AS b UNION ALL SELECT 7, 8) x ON o.qty = x.a LIMIT 4;
WITH x (a, b) AS (VALUES (3, 4), (7, 8), (1, 1)) SELECT o.id, x.a FROM o JOIN x ON o.qty > x.a AND o.cust = x.b LIMIT 4;
SELECT o.id, x.m FROM o, (SELECT max(cust) AS m, 5 AS n FROM o) x WHERE o.cust > x.m - 2;
