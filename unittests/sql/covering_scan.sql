-- A scan that reads only columns one index holds walks that index, as
-- SQLite's covering index scans: rows (and DISTINCT, group_concat) in its order.
CREATE TABLE u (id INTEGER PRIMARY KEY, name TEXT, age INT, city TEXT);
INSERT INTO u VALUES (1,'cy',30,'x'),(2,'ann',25,'y'),(3,'bob',30,'x'),(4,'dee',20,'z');
CREATE INDEX un ON u(name);
CREATE INDEX ua ON u(age, city);
SELECT name FROM u;
SELECT id, name FROM u;
SELECT name, age FROM u;
SELECT DISTINCT age FROM u;
SELECT city FROM u;
SELECT age, city FROM u WHERE city > 'w';
SELECT count(*) FROM u;
SELECT name FROM u LIMIT 2;
SELECT * FROM u;
SELECT name FROM u WHERE id > 1;
SELECT group_concat(name) FROM u;
SELECT age, group_concat(city) FROM u GROUP BY age;
EXPLAIN QUERY PLAN SELECT name FROM u;
