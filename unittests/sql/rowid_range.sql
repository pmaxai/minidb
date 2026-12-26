-- Behind the columns of an index comes the rowid: a bound on it after equal
-- keys (ixterms.c, joinkeys.c, colidx_find.c)
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, day TEXT, amount INT);
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 600)
INSERT INTO o SELECT v, v % 7, '2026-01-' || (10 + v % 20), v * 37 % 100 FROM n;
CREATE INDEX o_cust ON o (cust);
CREATE INDEX o_part ON o (amount) WHERE day > '2026-01-20';
CREATE INDEX o_expr ON o (amount % 5);
SELECT id, amount FROM o WHERE cust = 3 AND id > 580;
SELECT id FROM o WHERE cust = 3 AND id BETWEEN 20 AND 40.5 ORDER BY id DESC;
SELECT id FROM o WHERE cust IN (1, 2) AND rowid < 12;
SELECT id FROM o WHERE cust = 3 AND id < 'x' AND id > '590';
SELECT id FROM o WHERE cust = 3 AND id > NULL;
SELECT id FROM o WHERE amount = 37 AND day > '2026-01-20' AND id > 300;
SELECT id FROM o WHERE amount % 5 = 2 AND id >= 590;
SELECT count(*) FROM o a WHERE NOT EXISTS (SELECT 1 FROM o b WHERE b.cust = a.cust AND b.id > a.id);
SELECT id, (SELECT b.id FROM o b WHERE b.cust = a.cust AND b.id < a.id ORDER BY b.id DESC LIMIT 1) FROM o a WHERE id IN (3, 10, 599);
SELECT id, (SELECT sum(b.amount) FROM o b WHERE b.cust = a.cust AND b.id <= a.id) FROM o a WHERE id IN (3, 10, 599);
SELECT a.id, b.id FROM o a JOIN o b ON b.cust = a.cust AND b.id > a.id WHERE a.id > 590;
SELECT a.id, count(b.id) FROM o a LEFT JOIN o b ON b.cust = a.cust AND b.id BETWEEN a.id + 1 AND a.id + 14 WHERE a.id > 580 AND a.cust < 3 GROUP BY a.id;
-- rows that came, went and moved since the index was sorted
DELETE FROM o WHERE id = 598;
UPDATE o SET cust = 3 WHERE id = 597;
INSERT INTO o VALUES (601, 3, 'later', 1), (700, 3, 'later', 2);
SELECT id FROM o WHERE cust = 3 AND id > 590;
UPDATE o SET id = 650 WHERE id = 3;
SELECT id FROM o WHERE cust = 3 AND id > 596;
SELECT id FROM o WHERE cust = 3 AND id < 20;
EXPLAIN QUERY PLAN SELECT id FROM o WHERE cust = 3 AND id > 590;
EXPLAIN QUERY PLAN SELECT a.id, b.id FROM o a JOIN o b ON b.cust = a.cust AND b.id > a.id WHERE a.id > 590;
