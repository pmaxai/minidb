-- BETWEEN (and constant < column) on another table's column while a table
-- without INTEGER PRIMARY KEY is the outermost: no range of its rowids
CREATE TABLE i (oid INT, n INT);
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, day TEXT);
CREATE TABLE c (id INTEGER PRIMARY KEY, city TEXT);
CREATE INDEX i_oid ON i (oid);
CREATE INDEX o_cust ON o (cust);
CREATE INDEX o_day ON o (day);
CREATE INDEX c_city ON c (city);
WITH RECURSIVE s(k) AS (SELECT 1 UNION ALL SELECT k + 1 FROM s WHERE k < 60) INSERT INTO o SELECT k, k % 20, date('2026-03-01', '+' || k || ' days') FROM s;
WITH RECURSIVE s(k) AS (SELECT 0 UNION ALL SELECT k + 1 FROM s WHERE k < 19) INSERT INTO c SELECT k, 'city' || (k % 5) FROM s;
WITH RECURSIVE s(k) AS (SELECT 1 UNION ALL SELECT k + 1 FROM s WHERE k < 90) INSERT INTO i SELECT k % 60 + 1, k FROM s;
SELECT count(*), sum(i.n) FROM i JOIN o ON i.oid = o.id WHERE o.day BETWEEN '2026-03-05' AND '2026-03-09';
SELECT count(*), sum(i.n) FROM i, o WHERE i.oid = o.id AND o.cust BETWEEN 3 AND 5 AND i.n < 40;
SELECT count(*), sum(i.n) FROM i JOIN o ON i.oid = o.id WHERE 15 < o.cust;
SELECT count(*), sum(i.n) FROM i JOIN o ON i.oid = o.id JOIN c ON c.id = o.cust WHERE c.city BETWEEN 'city1' AND 'city2';
SELECT count(*), sum(i.n) FROM i LEFT JOIN o ON i.oid = o.id LEFT JOIN c ON c.id = o.cust WHERE c.id BETWEEN 4 AND 6;
SELECT count(*) FROM i JOIN o ON i.oid = o.id WHERE i.rowid BETWEEN 10 AND 20 AND 30 > i.rowid;
