-- What a query wants of a view made of UNION, INTERSECT or EXCEPT goes into its cores (push.c).
CREATE TABLE p(id INTEGER PRIMARY KEY, name TEXT, kind INT, price REAL, tag TEXT COLLATE NOCASE);
CREATE TABLE q(id INTEGER PRIMARY KEY, name TEXT, kind INT, price REAL, tag TEXT);
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 6000)
INSERT INTO p SELECT i, 'n' || (i % 900), i % 7, (i % 50) / 4.0, CASE i % 3 WHEN 0 THEN 'Red' WHEN 1 THEN 'red' END FROM s;
INSERT INTO q SELECT id + 3000, name, kind, price, tag FROM p WHERE id % 2;
CREATE VIEW u AS SELECT id, name, kind, price FROM p UNION SELECT id, name, kind, price FROM q;
CREATE VIEW i AS SELECT name, price FROM p INTERSECT SELECT name, price FROM q WHERE kind = 3;
CREATE VIEW e(n, k) AS SELECT name, kind FROM p EXCEPT SELECT name, kind FROM q WHERE id > 4000;
CREATE VIEW m AS SELECT id, tag FROM p WHERE id < 50 UNION SELECT id, tag FROM q WHERE id < 3050;
SELECT * FROM u WHERE id = 3001;
SELECT count(*), sum(price) FROM u WHERE kind = 2;
SELECT * FROM u ORDER BY price DESC, id LIMIT 3 OFFSET 2;
SELECT id, price FROM u WHERE name = 'n17' ORDER BY id DESC LIMIT 4;
SELECT kind, name FROM u ORDER BY kind, name LIMIT 3;
SELECT * FROM i ORDER BY price, name LIMIT 4;
SELECT count(*) FROM i WHERE price > 6 AND name < 'n5';
SELECT * FROM e WHERE n LIKE 'n1_' ORDER BY k DESC, n LIMIT 5;
SELECT count(*), min(n), max(k) FROM e WHERE k BETWEEN 2 AND 4;
-- a set keeps one of 'Red' and 'red': which one is not for a condition to decide
SELECT count(*) FROM m WHERE tag = 'red';
SELECT count(*) FROM m WHERE tag IS NOT NULL AND id > 40;
SELECT DISTINCT u.name, q.kind FROM q JOIN u ON u.id = q.id WHERE q.kind = 1 ORDER BY u.name, q.kind LIMIT 3;
-- DISTINCT with a LIMIT keeps the best rows only
SELECT DISTINCT price, kind FROM p ORDER BY price DESC, kind LIMIT 4;
SELECT DISTINCT tag, kind FROM p ORDER BY kind DESC, tag DESC LIMIT 4 OFFSET 1;
SELECT DISTINCT kind + 1 AS k, price FROM p WHERE id > 20 ORDER BY 2, k DESC LIMIT 5;
SELECT DISTINCT name COLLATE NOCASE AS n FROM p ORDER BY n COLLATE BINARY DESC LIMIT 3;
SELECT DISTINCT kind FROM p ORDER BY kind LIMIT 100;
SELECT DISTINCT kind FROM p ORDER BY -kind LIMIT 2;
