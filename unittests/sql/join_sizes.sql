-- Joins whose result does not show the order of the rows loop by the tables' real sizes (joinown.c): counts, sums, min and max, whole or by groups; not where a bare column, group_concat, or a text of another case would show it.
CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, city TEXT, vip INT);
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, amount REAL, note TEXT COLLATE NOCASE);
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 500) INSERT INTO c SELECT v, 'cust ' || v, 'city ' || v % 7, v % 50 = 0 FROM g;
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 6000) INSERT INTO o SELECT v, nullif(v * 7 % 503, 3), v % 97 / 2.0, CASE v % 4 WHEN 0 THEN 'A' WHEN 1 THEN 'a' WHEN 2 THEN 'b' END FROM g;
CREATE INDEX o_cust ON o (cust);
SELECT count(*), sum(o.amount), min(o.id), max(c.name) FROM o JOIN c ON c.id = o.cust WHERE c.name LIKE '%99%';
EXPLAIN QUERY PLAN SELECT count(*), sum(o.amount), min(o.id), max(c.name) FROM o JOIN c ON c.id = o.cust WHERE c.name LIKE '%99%';
SELECT c.city, count(*), total(o.amount) FROM o JOIN c ON c.id = o.cust WHERE c.vip GROUP BY c.city ORDER BY 3 DESC, 1;
SELECT c.id, c.name, count(DISTINCT o.amount) FROM c JOIN o ON o.cust = c.id WHERE o.id % 1000 = 5 GROUP BY c.id HAVING count(*) > 0 ORDER BY c.id;
EXPLAIN QUERY PLAN SELECT c.id, c.name, count(DISTINCT o.amount) FROM c JOIN o ON o.cust = c.id WHERE o.id % 1000 = 5 GROUP BY c.id HAVING count(*) > 0 ORDER BY c.id;
SELECT count(*), count(c.id) FROM o LEFT JOIN c ON c.id = o.cust AND c.vip WHERE o.id % 500 = 1;
SELECT count(*), count(o.id) FROM c LEFT JOIN o ON o.cust = c.id AND o.id % 500 = 1 WHERE c.city = 'city 3';
SELECT c.city, group_concat(o.id) FROM o JOIN c ON c.id = o.cust WHERE c.vip AND o.id < 700 GROUP BY c.city;
SELECT c.city, o.id, max(o.id) FROM o JOIN c ON c.id = o.cust WHERE c.vip GROUP BY c.city;
SELECT o.note, count(*), min(o.note) FROM o JOIN c ON c.id = o.cust WHERE c.vip GROUP BY o.note;
SELECT count(*) FROM c CROSS JOIN o ON c.id = o.cust WHERE o.id % 1000 = 5;
EXPLAIN QUERY PLAN SELECT count(*) FROM c CROSS JOIN o ON c.id = o.cust WHERE o.id % 1000 = 5;
SELECT count(*), sum(a.id) FROM c a, c b, o WHERE a.city = b.city AND o.cust = b.id AND a.id = 5 AND b.id < 100;
