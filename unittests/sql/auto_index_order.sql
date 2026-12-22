-- Rows of a join in the order of SQLite's automatic index (the columns looked up, then the others the query reads).
CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT);
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, item TEXT, qty INT);
INSERT INTO c VALUES (1, 'ann'), (2, 'bob'), (3, 'cid');
INSERT INTO o VALUES (1, 1, 'pear', 3), (2, 2, 'fig', 1), (3, 1, 'apple', 9), (4, 1, 'pear', 1), (5, 2, 'date', 2), (6, 1, NULL, 4), (7, 2, 'apple', 2);
SELECT c.name, group_concat(o.item) FROM c LEFT JOIN o ON o.cust = c.id GROUP BY c.id;
SELECT c.name, group_concat(o.id) FROM c LEFT JOIN o ON o.cust = c.id GROUP BY c.id;
SELECT c.name, group_concat(o.qty), json_group_array(o.item) FROM c LEFT JOIN o ON o.cust = c.id GROUP BY c.id;
SELECT c.name, o.item FROM c LEFT JOIN o ON o.cust = c.id;
SELECT c.name, o.item FROM c LEFT JOIN o ON o.cust = c.id LIMIT 3;
-- one customer: SQLite scans o then
SELECT c.name, o.item FROM c LEFT JOIN o ON o.cust = c.id WHERE c.id = 1;
-- what a subquery reads counts too
SELECT c.name, o.id, (SELECT o.item || '!') FROM c LEFT JOIN o ON o.cust = c.id;
SELECT c.name, (SELECT group_concat(x.item) FROM c d LEFT JOIN o x ON x.cust = d.id WHERE d.id <= c.id) FROM c;
-- an index of its own: rowid order
CREATE INDEX o_cust ON o (cust);
SELECT c.name, group_concat(o.item) FROM c LEFT JOIN o ON o.cust = c.id GROUP BY c.id;
DROP INDEX o_cust;
-- more rows: the hash table's buckets are in that order
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 40) INSERT INTO o SELECT 10 + v, 1 + v % 3, 'i' || (v * 7 % 11), v % 5 FROM g;
SELECT c.name, group_concat(o.item) FROM c LEFT JOIN o ON o.cust = c.id GROUP BY c.id;
SELECT c.name, group_concat(o.id) FROM c JOIN o ON o.cust = c.id AND o.qty = 2 GROUP BY c.id;
