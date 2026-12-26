-- joins whose loops go by the tables' real sizes though the order of the rows shows: sorted as SQLite's loops find them (joinsort.c)
CREATE TABLE c (id INTEGER PRIMARY KEY, nk INT, city TEXT);
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, pri TEXT);
CREATE TABLE l (oid INT, n INT, part INT, qty INT, PRIMARY KEY (oid, n));
CREATE TABLE p (id INTEGER PRIMARY KEY, name TEXT, kind INT);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 400) INSERT INTO c SELECT i, i % 25, 'p' || (i % 5) FROM g;
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 9000) INSERT INTO o SELECT i, 1 + i * 7919 % 397, 'p' || (i % 5) FROM g;
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 18000) INSERT INTO l SELECT 1 + i * 7 % 9000, i % 11, 1 + i * 31 % 7500, i % 50 FROM g WHERE true ON CONFLICT DO NOTHING;
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 7500) INSERT INTO p SELECT i, 'part ' || i, i * 7 % 11 FROM g;
SELECT group_concat(kind) FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = 44;
SELECT id, (SELECT group_concat(qty || ':' || kind) FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id AND kind < 6) FROM c WHERE id < 5 ORDER BY id;
SELECT id, (SELECT name FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id) FROM c WHERE id < 5 ORDER BY id;
SELECT cust, name, max(qty) FROM p JOIN l ON p.id = part JOIN o ON oid = o.id WHERE cust < 6 AND qty < 40 GROUP BY cust;
SELECT DISTINCT kind, qty % 2 FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = 5;
SELECT DISTINCT pri FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = 5 AND kind = 2 LIMIT 3;
SELECT name, qty, sum(qty) OVER (PARTITION BY kind) FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = 5 AND kind IN (1, 2);
SELECT o.id, n, name FROM p JOIN l ON p.id = part JOIN o ON oid = o.id WHERE cust = 7 AND part IN (SELECT id FROM p WHERE kind > 5);
SELECT o.id, n, name FROM p JOIN l ON p.id = part JOIN o ON oid = o.id WHERE cust = 7 LIMIT 4 OFFSET 2;
SELECT o.id, n, c.city FROM c JOIN o ON cust = c.id LEFT JOIN l ON oid = o.id AND qty > 45 WHERE pri = 'p3' AND c.nk = 3 AND c.id < 30;
-- an index of two columns finds the rows of the inner table
CREATE INDEX lq ON l (part, qty);
SELECT group_concat(qty), group_concat(o.id) FROM p JOIN l ON part = p.id JOIN o ON o.id = oid WHERE cust BETWEEN 9 AND 10 AND kind = 4;
