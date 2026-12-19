-- Two-table inner joins loop in the order SQLite's planner picks: the
-- table the other can look up by rowid goes inside, so rows come in
-- SQLite's order without ORDER BY (a local WHERE term keeps a table outside).
CREATE TABLE customers (id INTEGER PRIMARY KEY, name TEXT);
CREATE TABLE orders (id INTEGER PRIMARY KEY, customer_id INTEGER, amount REAL);
INSERT INTO customers VALUES (1, 'ann'), (2, 'bob'), (3, 'cy');
INSERT INTO orders VALUES (1, 2, 10), (2, 1, 20), (3, 2, 30), (4, 3, 5), (5, 1, 7);
SELECT c.name, o.amount FROM customers c JOIN orders o ON o.customer_id = c.id;
SELECT c.name, o.amount FROM customers c, orders o WHERE o.customer_id = c.id;
SELECT c.name, o.amount FROM orders o JOIN customers c ON o.customer_id = c.id LIMIT 2;
SELECT c.name, group_concat(o.amount) FROM customers c JOIN orders o ON o.customer_id = c.id GROUP BY c.name;
SELECT c.name, o.amount FROM customers c LEFT JOIN orders o ON o.customer_id = c.id WHERE o.amount > 6;
