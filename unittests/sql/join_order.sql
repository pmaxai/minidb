-- joins: conditions carried over equalities, the outermost table found by an
-- index range or its column copies, hash tables where no index can serve
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, day TEXT, status TEXT, code TEXT COLLATE NOCASE);
CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, code TEXT, num TEXT, half REAL);
CREATE TABLE t (oid INT, tag INT);
CREATE INDEX o_cust ON o (cust);
CREATE INDEX o_day ON o (day);
CREATE INDEX t_oid ON t (oid);
WITH RECURSIVE s(k) AS (SELECT 1 UNION ALL SELECT k + 1 FROM s WHERE k < 3000) INSERT INTO o SELECT k, CASE WHEN k % 50 = 0 THEN NULL ELSE (k * 7) % 60 END, date('2026-01-01', '+' || (k % 300) || ' days'), CASE k % 3 WHEN 0 THEN 'open' WHEN 1 THEN 'paid' END, CASE WHEN k % 2 THEN 'CODE' ELSE 'code' END || (k % 90) FROM s;
WITH RECURSIVE s(k) AS (SELECT 0 UNION ALL SELECT k + 1 FROM s WHERE k < 69) INSERT INTO c SELECT k, 'c' || k, 'Code' || k, CASE WHEN k % 10 = 3 THEN NULL WHEN k % 2 THEN k || '.0' ELSE ' ' || k END, k / 2.0 FROM s;
WITH RECURSIVE s(k) AS (SELECT 1 UNION ALL SELECT k + 1 FROM s WHERE k < 900) INSERT INTO t SELECT k * 4, k % 13 FROM s;
-- the range on o.id is one on t.oid, too: t outside
EXPLAIN QUERY PLAN SELECT count(*), sum(t.tag) FROM o JOIN t ON t.oid = o.id JOIN c ON c.id = o.cust WHERE o.id BETWEEN 100 AND 200;
SELECT count(*), sum(t.tag) FROM o JOIN t ON t.oid = o.id JOIN c ON c.id = o.cust WHERE o.id BETWEEN 100 AND 200;
SELECT count(*), sum(o.id) FROM o JOIN c ON c.id = o.cust WHERE c.id = 7;
SELECT count(*), sum(o.id) FROM o LEFT JOIN c ON c.id = o.cust WHERE c.id > 57;
SELECT count(*), sum(o.id) FROM o LEFT JOIN c ON c.id = o.cust AND c.id > 57;
SELECT count(*), sum(o.id) FROM c JOIN o ON o.cust = c.id WHERE o.cust IN (3, 5, '7', 99);
-- the outermost table by an index range, by column copies, backwards
EXPLAIN QUERY PLAN SELECT count(*), min(c.name) FROM o JOIN c ON c.id = o.cust WHERE o.day BETWEEN '2026-02-01' AND '2026-02-03';
SELECT count(*), min(c.name) FROM o JOIN c ON c.id = o.cust WHERE o.day BETWEEN '2026-02-01' AND '2026-02-03';
SELECT count(*), sum(o.id) FROM o JOIN c ON c.id = o.cust WHERE o.status = 'open' AND o.id > 100;
SELECT count(*), sum(o.id) FROM o JOIN c ON c.id = o.cust WHERE o.status IS NULL;
SELECT o.id, c.name FROM o JOIN c ON c.id = o.cust WHERE o.status = 'paid' ORDER BY o.id DESC LIMIT 4;
SELECT o.id, c.name FROM o JOIN c ON c.id = o.cust WHERE o.status = 'paid' ORDER BY o.id LIMIT 3 OFFSET 700;
-- hash tables: a collation, conversions, expressions, NULLs
EXPLAIN QUERY PLAN SELECT count(*), sum(c.id) FROM c JOIN o ON o.code = c.code;
SELECT count(*), sum(c.id) FROM c JOIN o ON o.code = c.code;
SELECT count(*), sum(c.id) FROM c JOIN o ON c.code = o.code;
SELECT count(*), sum(c.id) FROM o LEFT JOIN c ON lower(o.code) = lower(c.code) WHERE o.id < 400;
SELECT count(*), sum(c.id), sum(o.id) FROM o JOIN c ON c.num = o.cust WHERE o.id < 1000;
SELECT count(*), sum(c.id), sum(o.id) FROM o JOIN c ON c.half + 1 = o.cust - 2 WHERE o.id < 1000;
SELECT count(*), sum(c.id), sum(o.id) FROM o LEFT JOIN c ON c.half = o.cust WHERE o.id < 1000;
SELECT count(*), sum(a.id) FROM c a LEFT JOIN c b ON a.num = b.num AND a.id <> b.id WHERE b.id IS NULL;
SELECT count(*), sum(c.id), count(o.id) FROM o RIGHT JOIN c ON c.half * 2 = o.cust + 30 AND o.id < 300;
SELECT c.id, (SELECT count(*) FROM o JOIN t ON t.oid = o.id AND t.tag + 0 = c.id WHERE o.cust < 20) FROM c WHERE c.id < 5;
SELECT count(*) FROM c a JOIN c b ON a.half = b.id JOIN c d ON d.half = b.half WHERE a.name || '' > 'c2';
-- a row of t without one in o: what o.id > 890 says about t.oid does not hold for its NULLs
DELETE FROM o WHERE id IN (892, 900);
SELECT t.oid, o.id FROM t LEFT JOIN o ON t.oid = o.id WHERE o.id > 890 AND o.id < 906;
SELECT count(*) FROM t LEFT JOIN o ON t.oid = o.id WHERE o.id BETWEEN 890 AND 906;
SELECT o.id, c.id FROM o LEFT JOIN c ON c.id = o.cust WHERE c.id = 7 AND o.id < 60;
SELECT count(*) FROM o LEFT JOIN c ON c.id = o.cust WHERE o.cust = 7;
