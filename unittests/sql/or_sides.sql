CREATE TABLE cust (id INTEGER PRIMARY KEY, name TEXT, city TEXT, vip INT);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 500) INSERT INTO cust SELECT i, 'Name '||i, 'City '||(i*7%47), i%2 FROM g;
CREATE INDEX cc ON cust (city);
CREATE INDEX cv ON cust (vip, name);
SELECT id FROM cust WHERE (city, vip) IN (VALUES ('City 5', 0), ('City 3', 1), ('City 9', 0));
SELECT id FROM cust WHERE (city, vip) IN (('City 5', 0), ('City 3', 1), ('City 9', 0));
SELECT id FROM cust WHERE (vip, name) IN (VALUES (0, 'Name 6'), (1, 'Name 41'), (1, 'Name 39'), (0, 'Name 5'));
SELECT id FROM cust WHERE (vip, name) IN ((0, 'Name 6'), (1, 'Name 41'), (1, 'Name 39'), (0, 'Name 5'));
SELECT id FROM cust WHERE (id, vip) IN (VALUES (9, 1), (3, 1), (6, 0));
SELECT id FROM cust WHERE (id, vip) IN ((9, 1), (3, 1), (6, 0));
SELECT id FROM cust WHERE (city = 'City 5' AND vip = 0) OR (city = 'City 3' AND id > 200) OR (city = 'City 9' AND vip = 1);
SELECT id FROM cust WHERE (city = 'City 5' AND vip = 0) OR (id = 3 AND vip = 1) OR (vip = 1 AND name = 'Name 77');
SELECT id FROM cust WHERE city = 'City 5' OR city = 'City 3' OR city = 'City 9';
SELECT id FROM cust WHERE ((city = 'City 5' AND vip = 0) OR (city = 'City 3' AND id > 200)) AND name LIKE '%4%';
SELECT id FROM cust WHERE id = 90 OR id < 4 OR id = 2;
SELECT id FROM cust WHERE (vip = 1 AND name = 'Name 3') OR (vip = 1 AND name = 'Name 21');
SELECT id FROM cust WHERE city = 'City 3' OR vip = 0 AND name > 'Name 95' LIMIT 12;
SELECT id, vip FROM cust WHERE city = 'City 3' OR name = 'Name 8' OR id = 8 ORDER BY vip;
SELECT vip, group_concat(id) FROM cust WHERE city = 'City 3' OR id < 6 GROUP BY vip;
SELECT id FROM cust WHERE (city = 'City 3' OR id = 7) AND name LIKE '%7%';
CREATE TABLE cp (n INTEGER PRIMARY KEY, id INT);
INSERT INTO cp (id) SELECT id FROM cust WHERE city = 'City 9' OR id IN (12, 4, 9) OR city = 'City 1';
SELECT * FROM cp;
CREATE TABLE many (id INTEGER PRIMARY KEY, a INT, b INT);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 9000) INSERT INTO many SELECT i, i * 7919 % 5003, i % 7 FROM g;
CREATE INDEX ma ON many (a);
SELECT count(*), sum(id) FROM many WHERE (a = 5 AND b = 1) OR (a = 77 AND b < 5) OR (id = 300 AND b = 6) OR (a BETWEEN 100 AND 120 AND b = 2);
SELECT count(*), sum(id) FROM many WHERE (id, b) IN ((1, 1), (2, 2), (3, 0), (10, 3), (11, 4), (12, 5), (13, 6), (14, 0), (15, 0), (16, 2), (17, 3), (18, 3), (19, 5), (20, 6), (21, 0), (22, 1), (23, 2), (24, NULL));

-- Sides that also read a table that comes later in the join: a row is not left
-- out for them before that table has its row.
CREATE TABLE later_p (id INTEGER PRIMARY KEY, a INT, b INT);
CREATE TABLE later_q (id INTEGER PRIMARY KEY, a INT);
INSERT INTO later_p WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 40) SELECT i, i % 5, i % 7 + 1 FROM c;
INSERT INTO later_q VALUES (1, 1), (2, 2), (3, 3);
CREATE INDEX later_p_a ON later_p (a);
SELECT q.id, p.id, r.id FROM later_q q CROSS JOIN later_p p CROSS JOIN later_p r ON r.id = p.b WHERE (r.a = q.a AND p.a = 3) OR (p.a = 4 AND r.b = 5) ORDER BY 1, 2;
SELECT p.a, count(*) FROM later_q q CROSS JOIN later_p p CROSS JOIN later_p r ON r.id = p.b WHERE (r.a = q.a AND p.a = 3) OR (p.a = 3 AND r.b = 5) GROUP BY p.a;
