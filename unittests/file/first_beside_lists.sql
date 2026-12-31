-- The first rows by an index beside x [NOT] IN (SELECT …), from the file: the
-- list is read once a row passes the other conditions
CREATE TABLE u(id INTEGER PRIMARY KEY, name TEXT, blocked INT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<900) INSERT INTO u SELECT i, 'u'||i, i % 7 = 0 FROM n;
CREATE TABLE o(id INTEGER PRIMARY KEY, uid INT, at INT, s TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i<9000) INSERT INTO o SELECT i, CASE WHEN i % 50 THEN i * 13 % 900 + 1 END, i * 7919 % 9001, CASE i % 3 WHEN 0 THEN '{"k":1}' ELSE 'no' END FROM n;
CREATE INDEX oa ON o(at);
-- process
SELECT id, uid FROM o WHERE uid NOT IN (SELECT id FROM u WHERE blocked) ORDER BY at DESC LIMIT 5;
-- process
SELECT o.id, u.name FROM o JOIN u ON u.id = o.uid WHERE o.uid NOT IN (SELECT id FROM u WHERE blocked) ORDER BY o.at LIMIT 5 OFFSET 3;
-- process
SELECT id FROM o WHERE uid IN (SELECT id FROM u WHERE blocked) AND s = 'no' ORDER BY at LIMIT 4;
-- process
SELECT id FROM o WHERE uid NOT IN (SELECT NULL FROM u) ORDER BY at LIMIT 4;
-- process
SELECT id FROM o WHERE uid NOT IN (SELECT id FROM u WHERE id < 0) ORDER BY at LIMIT 4;
-- process
SELECT id FROM o WHERE (id < 40 OR uid IN (SELECT id FROM u WHERE name LIKE 'u1%')) ORDER BY id DESC LIMIT 4;
-- process
SELECT id FROM o WHERE id < 0 AND uid IN (SELECT json_extract(s, '$.k') FROM o) ORDER BY at LIMIT 4;
-- process
SELECT id FROM o WHERE uid IN (SELECT json_extract(s, '$.k') FROM o) ORDER BY at LIMIT 4;
-- process
DELETE FROM o WHERE at > 8990;
SELECT id, uid FROM o WHERE uid NOT IN (SELECT id FROM u WHERE blocked) ORDER BY at DESC LIMIT 5;
