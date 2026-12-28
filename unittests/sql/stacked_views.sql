-- Conditions go down through views on views, joins and WITH tables, and from
-- one side of an equality to the other (push.c, itemcols.c).
CREATE TABLE customers (id INTEGER PRIMARY KEY, name TEXT, region TEXT, code REAL);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300) INSERT INTO customers SELECT i, 'c' || i, 'r' || (i % 20), i FROM n;
CREATE TABLE orders (id INTEGER PRIMARY KEY, customer_id INT, x REAL, day TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 6000) INSERT INTO orders SELECT i, i * 79 % 301, i % 100 / 4.0, date('2026-01-01', '+' || (i % 365) || ' days') FROM n;
CREATE INDEX oc ON orders (customer_id);
CREATE VIEW cs AS SELECT c.id, c.name, c.region, s.n, s.total FROM customers c JOIN (SELECT customer_id, count(*) AS n, sum(x) AS total FROM orders GROUP BY customer_id) s ON s.customer_id = c.id;
CREATE VIEW st AS SELECT customer_id, count(*) AS n, sum(x) AS total FROM orders GROUP BY customer_id;
CREATE VIEW cs2 AS SELECT c.id, c.name, c.region, s.n, s.total FROM customers c LEFT JOIN st s ON s.customer_id = c.id;
CREATE VIEW lastone AS SELECT o.* FROM (SELECT *, row_number() OVER (PARTITION BY customer_id ORDER BY day DESC, id DESC) AS rn FROM orders) o WHERE rn = 1;
CREATE VIEW cl AS SELECT c.name, l.day, l.x, c.id, l.id AS oid FROM customers c JOIN lastone l ON l.customer_id = c.id;
CREATE VIEW ev AS SELECT id, customer_id, day, 'order' AS kind FROM orders UNION ALL SELECT id, id, '2026-01-01', 'customer' FROM customers;
CREATE VIEW ce AS SELECT c.name, e.* FROM customers c JOIN ev e ON e.customer_id = c.id;
SELECT * FROM cs WHERE id = 5;
SELECT * FROM cs WHERE name = 'c77';
SELECT * FROM cs2 WHERE id IN (5, 6, 7) ORDER BY id;
SELECT * FROM cs2 WHERE region = 'r7' ORDER BY total DESC, id LIMIT 5;
SELECT * FROM cl WHERE id = 9;
SELECT * FROM cl WHERE name = 'c9';
SELECT * FROM lastone WHERE customer_id = 9;
SELECT count(*), max(id), min(day) FROM ce WHERE name = 'c9';
SELECT kind, count(*) FROM ce WHERE customer_id BETWEEN 9 AND 11 GROUP BY kind ORDER BY kind;
SELECT * FROM ce WHERE kind = 'customer' AND name = 'c10';
SELECT * FROM (SELECT * FROM cs) WHERE id = 5;
WITH a AS (SELECT * FROM cs), b AS (SELECT * FROM a WHERE id < 100) SELECT count(*), sum(total) FROM b;
WITH orders AS (SELECT 1 AS customer_id, 2 AS n) SELECT * FROM cs2 JOIN orders USING (n) WHERE id < 3;
WITH a(k, m) AS (SELECT customer_id, count(*) FROM orders GROUP BY 1) SELECT * FROM (WITH customers AS (SELECT 7 AS id) SELECT * FROM customers JOIN a ON k = id) WHERE m > 3 AND k = 7;
-- (5 and 5.0 are equal, their texts are not)
CREATE VIEW cc AS SELECT c.id, s.n FROM customers c JOIN (SELECT code AS k, count(*) AS n FROM customers GROUP BY code) s ON s.k = c.id;
SELECT * FROM cc WHERE id LIKE '5';
SELECT * FROM cc WHERE id = '5';
-- (a condition on an outer row's column goes nowhere, and no LIMIT with it)
SELECT x.id, (SELECT y.id FROM (SELECT id, customer_id AS p, lower(day) AS q FROM orders UNION ALL SELECT id, id, name FROM customers) y WHERE +x.id = y.p ORDER BY y.id DESC LIMIT 1) FROM customers x WHERE x.id < 5;
SELECT id, (SELECT oid FROM cl WHERE cl.id = customers.id) FROM customers WHERE id IN (1, 9);
