-- Joins with more conditions than the equality that finds a level's rows
-- (joinbounds.c), by several equalities (hashjoin.c), and scalar subqueries by
-- several keys (subranges.c); window functions by keys of all kinds
-- (winkeys.c). Checked against SQLite.
CREATE TABLE d (cust INT, day INT, x REAL, tag TEXT);
INSERT INTO d WITH RECURSIVE c(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM c WHERE i < 5999) SELECT i / 60, i % 60, (i * 7919 % 1000) / 10.0, CASE i % 11 WHEN 0 THEN NULL ELSE 'same start ' || (i % 5) END FROM c;
INSERT INTO d VALUES (3, 5.5, 1, 'x'), (3, 'text', 2, 'x'), (3, NULL, 3, 'x'), (3, x'00', 4, 'x'), (NULL, 1, 5, 'x'), (3, 9007199254740993, 6, 'x'), (3, -1e300, 7, 'x');
SELECT count(*), sum(b.day) FROM d a JOIN d b ON b.cust = a.cust AND b.day BETWEEN a.day - 7 AND a.day - 1 WHERE a.cust <> 3;
SELECT count(*), count(b.x) FROM d a LEFT JOIN d b ON b.cust = a.cust AND b.day < a.day AND b.tag > a.tag;
SELECT count(*) FROM d a JOIN d b ON b.cust = a.cust AND b.day <> a.day;
SELECT a.rowid, b.rowid FROM d a JOIN d b ON b.cust = a.cust AND b.day >= a.day AND b.day <= a.day + 1 WHERE a.rowid > 6000 OR a.rowid < 3 ORDER BY 1, 2;
SELECT count(*), round(sum(a.x - b.x), 1) FROM d a JOIN d b ON a.cust = b.cust AND a.day = b.day + 1;
SELECT count(*), round(sum(a.x - b.x), 1) FROM d a JOIN d b ON a.cust IS b.cust AND a.day IS b.day AND a.tag IS b.tag;
SELECT count(*), count(p), round(sum(p), 1) FROM (SELECT (SELECT b.x FROM d b WHERE b.cust = a.cust AND b.day = a.day - 1) AS p FROM d a);
SELECT count(*) FROM d a WHERE NOT EXISTS (SELECT 1 FROM d b WHERE b.cust = a.cust AND b.day = a.day + 1);
SELECT max(r), sum(r), count(DISTINCT r) FROM (SELECT rank() OVER (PARTITION BY cust ORDER BY day DESC NULLS LAST) AS r FROM d);
SELECT rowid, dense_rank() OVER (ORDER BY day), lag(x) OVER (PARTITION BY cust ORDER BY day, x DESC), count(*) OVER (PARTITION BY tag COLLATE NOCASE) FROM d WHERE rowid > 5998 ORDER BY 1;
SELECT rowid, sum(x) OVER (ORDER BY x DESC ROWS BETWEEN 2 PRECEDING AND CURRENT ROW), percent_rank() OVER (ORDER BY tag, x) FROM d WHERE cust = 3 AND rowid % 9 = 0 ORDER BY x DESC;
