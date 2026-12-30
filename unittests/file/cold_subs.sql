-- Correlated subqueries on tables in the file: their rows for all keys at once
-- (coldhold.c); the first groups and rows of one table (lead.c)
CREATE TABLE u (id INTEGER PRIMARY KEY, name TEXT);
CREATE TABLE o (id INTEGER PRIMARY KEY, uid INT, at TEXT, total REAL);
CREATE TABLE i (oid INT, line INT, pid INT, qty INT, PRIMARY KEY (oid, line)) WITHOUT ROWID;
CREATE TABLE p (id INTEGER PRIMARY KEY, price REAL);
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 6000) INSERT INTO u SELECT v, 'user ' || v FROM n;
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 9000) INSERT INTO o SELECT v, v * 7 % 6100, date('2024-01-01', (v / 30) || ' days'), v % 100 FROM n;
WITH RECURSIVE n(v) AS (SELECT 3 UNION ALL SELECT v + 1 FROM n WHERE v < 24000) INSERT INTO i SELECT v / 3, v % 3, v % 5000 + 1, v % 9 FROM n WHERE v % 7;
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 5000) INSERT INTO p SELECT v, v % 50 FROM n;
CREATE INDEX o_uid ON o (uid, at);
-- process
SELECT count(*), sum(s), sum(c) FROM (SELECT id, (SELECT sum(qty) FROM i WHERE i.oid = o.id) AS s, (SELECT count(*) FROM i WHERE i.oid = o.id) AS c FROM o WHERE id BETWEEN 100 AND 400);
-- process
SELECT id, (SELECT sum(qty) FROM i WHERE i.oid = o.id) FROM o WHERE id BETWEEN 7990 AND 8060 ORDER BY 2 DESC, 1 LIMIT 3;
-- process
SELECT id FROM o WHERE at BETWEEN '2024-09-10' AND '2024-09-14' AND EXISTS (SELECT 1 FROM i WHERE i.oid = o.id AND i.qty = 8) ORDER BY id;
SELECT count(*) FROM o WHERE at < '2024-01-10' AND NOT EXISTS (SELECT 1 FROM i WHERE i.oid = o.id AND i.qty = 8);
-- process
SELECT u.id, (SELECT o.at FROM o WHERE o.uid = u.id ORDER BY o.at DESC LIMIT 1) AS last FROM u WHERE u.id BETWEEN 40 AND 100 ORDER BY last DESC, u.id LIMIT 4;
-- process
SELECT o.id, (SELECT sum(i.qty * p.price) FROM i JOIN p ON p.id = i.pid WHERE i.oid = o.id) FROM o WHERE o.id BETWEEN 500 AND 560 ORDER BY 2 DESC LIMIT 3;
-- process
INSERT INTO i VALUES (510, 7, 1, 1000);
UPDATE o SET uid = 41 WHERE id = 3;
DELETE FROM i WHERE oid = 511;
-- process
SELECT o.id, (SELECT sum(i.qty) FROM i WHERE i.oid = o.id) FROM o WHERE o.id BETWEEN 505 AND 560 ORDER BY 2 DESC, 1 LIMIT 3;
SELECT (SELECT count(*) FROM i WHERE i.oid = o.id) FROM o WHERE o.id = 511;
SELECT u.id, (SELECT count(*) FROM o WHERE o.uid = u.id) FROM u WHERE u.id BETWEEN 40 AND 100 ORDER BY 2 DESC, 1 LIMIT 3;
-- process
SELECT o.id FROM o WHERE EXISTS (SELECT 1 FROM i WHERE i.oid = o.id AND i.qty > 5) ORDER BY o.id DESC LIMIT 5;
SELECT o.id FROM o WHERE (SELECT count(*) FROM i WHERE i.oid = o.id) = 2 ORDER BY o.id DESC LIMIT 5 OFFSET 3;
SELECT o.id FROM o WHERE o.total = (SELECT max(x.total) FROM o x WHERE x.uid = o.uid) ORDER BY o.uid, o.id LIMIT 5;
-- process
SELECT uid, sum(total), count(*) FROM o GROUP BY uid ORDER BY uid LIMIT 4;
SELECT uid, sum(total), max(at) FROM o GROUP BY uid ORDER BY uid DESC LIMIT 4 OFFSET 2;
SELECT uid, count(*) FROM o WHERE total > 90 GROUP BY uid HAVING count(*) > 1 ORDER BY uid LIMIT 4;
SELECT oid, sum(qty) FROM i GROUP BY oid ORDER BY oid DESC LIMIT 3;
SELECT DISTINCT uid FROM o ORDER BY uid DESC LIMIT 3;
-- process
UPDATE o SET total = (SELECT sum(qty) FROM i WHERE i.oid = o.id) WHERE id BETWEEN 700 AND 900 AND (SELECT count(*) FROM i WHERE i.oid = o.id) > 1;
DELETE FROM o WHERE id BETWEEN 1200 AND 1400 AND NOT EXISTS (SELECT 1 FROM i WHERE i.oid = o.id AND i.qty > 4);
UPDATE o SET uid = (SELECT max(x.uid) FROM o x WHERE x.uid = o.uid AND x.id <> o.id) WHERE id BETWEEN 2000 AND 2200;
-- process
SELECT sum(total), count(*), count(uid), sum(uid) FROM o;
SELECT id, uid, total FROM o WHERE id IN (700, 702, 800, 1200, 1201, 1203, 2001, 2100) ORDER BY id;
-- process
SELECT count(*) FROM u WHERE EXISTS (SELECT 1 FROM p WHERE p.price = 10 AND p.rowid = u.rowid);
-- process
SELECT count(*) FROM u WHERE (SELECT u.rowid) > 10;
-- process
SELECT count(name) FROM u WHERE (SELECT count(*) FROM p WHERE p.price = 10 AND p.id = u.rowid) = 1;
-- process
UPDATE u SET name = name || '!' WHERE EXISTS (SELECT p.rowid FROM p WHERE p.price = 10 AND p.rowid = u.rowid);
SELECT count(*) FROM u WHERE name LIKE '%!';
