-- a large table with an index on an expression, joined to a small one: WHERE u.city = … says nothing of u.name's order
CREATE TABLE u (id INTEGER PRIMARY KEY, name TEXT, city TEXT);
CREATE TABLE o (id INTEGER PRIMARY KEY, uid INT, k INT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 1200) INSERT INTO u SELECT i, 'n' || (i * 7919 % 1201), CASE i % 3 WHEN 0 THEN 'Oslo' WHEN 1 THEN 'Rome' ELSE 'Bonn' END FROM n;
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 12000) INSERT INTO o SELECT i, 1 + i * 31 % 1200, i % 17 FROM n;
CREATE INDEX ok ON o (k * 2);
CREATE INDEX ou ON o (uid);
SELECT u.name FROM u JOIN o ON o.uid = u.id WHERE u.city = 'Oslo' ORDER BY u.name LIMIT 5 OFFSET 20;
SELECT u.name, o.k FROM o JOIN u ON o.uid = u.id WHERE u.city = 'Rome' ORDER BY u.name DESC, o.id LIMIT 5;
SELECT u.city, u.name, count(*) FROM o JOIN u ON o.uid = u.id WHERE u.city = 'Bonn' GROUP BY u.name ORDER BY u.name LIMIT 3;
SELECT u.name, o.id FROM o JOIN u ON o.uid = u.id WHERE u.name = 'n7' ORDER BY u.city, o.id DESC LIMIT 3;
CREATE TABLE t (a, b, c TEXT);
INSERT INTO t VALUES (3, 1, 'x'), (2, 1, 'y'), (1, 1, 'z'), (5, NULL, 'x'), (4, NULL, 'yy');
CREATE INDEX tb ON t (substr(b, 1, 2), a);
SELECT group_concat(a ORDER BY length(c), b) FROM t;
SELECT group_concat(a ORDER BY b) FROM t;
