-- correlated subqueries that join large tables: loops by the tables' real sizes, kept for all runs (joinown.c)
CREATE TABLE c (id INTEGER PRIMARY KEY, nk INT, city TEXT);
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, pri TEXT);
CREATE TABLE l (oid INT, n INT, part INT, qty INT, PRIMARY KEY (oid, n));
CREATE TABLE p (id INTEGER PRIMARY KEY, name TEXT, kind INT);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 400) INSERT INTO c SELECT i, i % 25, 'p' || (i % 5) FROM g;
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 9000) INSERT INTO o SELECT i, 1 + i * 7919 % 397, 'p' || (i % 5) FROM g;
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 18000) INSERT INTO l SELECT 1 + i / 2, i % 2, 1 + i * 31 % 7500, i % 50 FROM g;
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 7500) INSERT INTO p SELECT i, 'part ' || i, i * 7 % 11 FROM g;
SELECT id, (SELECT count(DISTINCT kind) || '/' || count(*) || '/' || sum(qty) FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id) FROM c WHERE id < 6 ORDER BY id;
SELECT id FROM c WHERE id < 40 AND EXISTS (SELECT 1 FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id AND kind = 3 AND qty = 7) ORDER BY id;
SELECT id FROM c WHERE id < 60 AND 7 IN (SELECT qty FROM o JOIN l ON oid = o.id WHERE cust = c.id) ORDER BY id;
SELECT id FROM c WHERE id < 40 AND nk NOT IN (SELECT qty FROM l JOIN o ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id AND kind <> 4) ORDER BY id;
SELECT id, (SELECT name FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id ORDER BY kind DESC, p.id LIMIT 1) AS a, (SELECT name FROM l JOIN p ON p.id = part JOIN o ON o.id = oid WHERE cust = c.id ORDER BY part DESC LIMIT 1 OFFSET 1) AS b FROM c WHERE id < 6 ORDER BY id;
SELECT id, (SELECT kind FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id GROUP BY kind ORDER BY count(*) DESC, kind LIMIT 1) FROM c WHERE id < 6 ORDER BY id;
SELECT id, (SELECT group_concat(kind) FROM (SELECT DISTINCT kind FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id AND qty < 9 ORDER BY kind)) FROM c WHERE id < 6 ORDER BY id;
-- all pairs of o and p would be read for all customers at once: that is given up
SELECT id, (SELECT count(p.id) FROM p JOIN o LEFT JOIN l ON oid = o.id AND p.id = part WHERE cust = c.id AND pri = c.city) FROM c WHERE id < 13 ORDER BY id;
SELECT count(*), sum(id) FROM c WHERE EXISTS (SELECT 1 FROM p JOIN o LEFT JOIN l ON oid = o.id AND p.id = part WHERE cust = c.id AND p.id > 7400) AND id < 30;
UPDATE c SET nk = (SELECT sum(qty) FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id AND kind = c.nk % 11) WHERE id < 100;
SELECT count(*), sum(nk), max(nk), sum(nk * id) FROM c;
DELETE FROM c WHERE (SELECT min(kind) FROM o JOIN l ON oid = o.id JOIN p ON p.id = part WHERE cust = c.id AND qty > 40) > 1;
SELECT count(*), sum(id) FROM c;
