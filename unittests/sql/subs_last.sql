-- Conditions with subqueries are tested after the others (subquery.c
-- subs_last), in SELECT, UPDATE and DELETE; the answers stay the same.
CREATE TABLE o(id INTEGER PRIMARY KEY, cust INT, amount INT, note TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i < 400) INSERT INTO o SELECT i, i*7%60, i*37%500, CASE WHEN i%9 THEN 'n'||i%5 END FROM n;
CREATE TABLE c(id INTEGER PRIMARY KEY, city TEXT);
INSERT INTO c SELECT DISTINCT cust, 'c'||cust%7 FROM o;
SELECT count(*), sum(id) FROM o WHERE amount > (SELECT avg(x.amount) FROM o x WHERE x.cust = o.cust) AND cust < 9;
SELECT count(*), sum(id) FROM o WHERE EXISTS (SELECT 1 FROM c WHERE c.id = o.cust AND c.city = 'c3') AND amount > 100 AND note IS NOT NULL;
SELECT count(*), sum(id) FROM o WHERE cust IN (SELECT id FROM c WHERE city = 'c2') AND id % 2 AND amount IN (SELECT amount FROM o WHERE id < 200) AND cust > 20;
SELECT o.id, c.city FROM o LEFT JOIN c ON c.id = o.cust AND c.city > 'c4' WHERE o.amount = (SELECT max(amount) FROM o x WHERE x.cust = o.cust) AND c.city IS NULL ORDER BY o.id LIMIT 6;
SELECT count(*) FROM o WHERE (SELECT NULL) AND cust < 5;
SELECT count(*) FROM o WHERE (SELECT 1) AND 0;
SELECT count(*) FROM o WHERE nope > (SELECT 1) AND cust < 5;
SELECT count(*) FROM o WHERE amount > (SELECT nope FROM c) AND cust < 0;
UPDATE o SET note = 'big' WHERE amount > (SELECT avg(x.amount) FROM o x WHERE x.cust = o.cust) AND cust < 9;
SELECT count(*), sum(id) FROM o WHERE note = 'big';
UPDATE o SET amount = amount + 1 WHERE amount = (SELECT min(x.amount) FROM o x WHERE x.cust = o.cust) AND note = 'big' RETURNING id;
UPDATE o SET amount = amount + 1 WHERE amount = (SELECT min(x.amount) FROM o x WHERE x.cust = o.cust) AND cust < 4 RETURNING id, amount;
DELETE FROM o WHERE id IN (SELECT max(x.id) FROM o x GROUP BY x.cust) AND cust > 40 AND amount > 250;
SELECT count(*), sum(id), sum(amount) FROM o;
DELETE FROM o WHERE NOT EXISTS (SELECT 1 FROM c WHERE c.id = o.cust AND c.city <> 'c1') AND cust < 30 RETURNING id;
UPDATE o SET note = 'x' WHERE amount > (SELECT nope FROM c) AND cust < 0;
DELETE FROM o WHERE abs(-9223372036854775807 - 1 + (SELECT 0)) > 0 AND cust < 0;
SELECT count(*), sum(id), sum(amount) FROM o;
