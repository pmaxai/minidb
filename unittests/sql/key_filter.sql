-- The outermost table of a join filtered by the keys of the inner ones (keyfilter.c), and
-- groups before a join that WHERE turns from FULL into inner (joingroups.c)
CREATE TABLE sales (id INTEGER PRIMARY KEY, prod INT, store INT, sku TEXT, amount REAL, note TEXT);
CREATE TABLE prod (id INTEGER PRIMARY KEY, sku TEXT, cat TEXT, price REAL);
CREATE TABLE store (id INTEGER PRIMARY KEY, region TEXT);
INSERT INTO prod WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 500) SELECT i, 'sku-' || i, 'cat' || (i % 20), i % 97 + 0.5 FROM g;
INSERT INTO store WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 30) SELECT i, 'r' || (i % 6) FROM g;
INSERT INTO sales WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 12000) SELECT i, nullif(i * 7919 % 550, 7), i * 104729 % 30 + 1, 'sku-' || (i * 31 % 600), i % 1000 / 7.0, CASE i % 3 WHEN 0 THEN 'x' END FROM g;
SELECT count(*), sum(s.amount) FROM sales s JOIN prod p ON p.id = s.prod WHERE p.cat = 'cat7';
SELECT count(*), sum(s.amount) FROM sales s JOIN prod p ON p.sku = s.sku WHERE p.cat = 'cat7';
SELECT count(*), sum(s.amount) FROM sales s JOIN prod p ON p.sku = 'sku-' || s.prod WHERE p.cat IN ('cat3', 'cat4');
SELECT s.id, p.sku, t.region FROM sales s JOIN prod p ON p.id = s.prod JOIN store t ON t.id = s.store WHERE p.cat = 'cat2' AND t.region = 'r1' LIMIT 7;
SELECT s.id, s.amount FROM sales s JOIN prod p ON p.id = s.prod WHERE p.price > 90 ORDER BY s.amount DESC, s.id LIMIT 5;
SELECT s.id, s.amount FROM sales s JOIN prod p ON p.sku = 'sku-' || s.prod WHERE p.cat = 'cat3' ORDER BY s.amount DESC, s.id LIMIT 5;
SELECT t.region, count(*), sum(s.amount), group_concat(s.id) FROM sales s JOIN store t ON t.id = s.store JOIN prod p ON p.id = s.prod AND p.price < 5 WHERE p.cat = 'cat1' GROUP BY t.region;
SELECT count(*), sum(p.price) FROM sales s LEFT JOIN prod p ON p.id = s.prod AND p.cat = 'cat7';
SELECT count(*), sum(s.amount) FROM sales s LEFT JOIN prod p ON p.id = s.prod JOIN store t ON t.id = s.store WHERE t.region = 'r2';
SELECT count(*), sum(s.amount) FROM sales s JOIN (SELECT id FROM prod WHERE price < 3 LIMIT 5) q ON q.id = s.prod;
SELECT count(*), sum(s.amount) FROM sales s JOIN prod p ON p.id = s.prod WHERE p.cat = 'none';
SELECT count(*), sum(s.amount) FROM sales s JOIN prod p ON p.price = s.prod + 0.5 WHERE p.cat = 'cat5';
SELECT s.id FROM sales s JOIN prod p ON p.id = s.prod WHERE p.cat = 'cat9' AND s.note IS NULL ORDER BY s.id DESC LIMIT 5;
SELECT (SELECT count(*) FROM sales s JOIN prod p ON p.id = s.prod WHERE p.cat = 'cat' || t.id AND s.store = t.id) FROM store t WHERE t.id < 6;
CREATE TABLE q (id INTEGER PRIMARY KEY, a INT, b REAL);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 6000) INSERT INTO q SELECT i, i % 9, CASE WHEN i % 700 THEN 3 ELSE 11 END FROM g;
CREATE TABLE r (id INTEGER PRIMARY KEY, a INT);
INSERT INTO r VALUES (1, 1), (2, 2), (3, NULL);
SELECT r.a, count(*), count(q.id) FROM r FULL JOIN q ON q.a = r.a AND q.b < 9 WHERE q.a = q.a AND r.id > 0 GROUP BY r.a;
SELECT q.a, count(*), count(r.id) FROM q FULL JOIN r ON r.a AND q.b BETWEEN -1 AND 9 WHERE r.a = r.a AND q.id > 0 GROUP BY q.a;
