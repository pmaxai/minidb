-- A join whose OR has conditions in common that no row of a table passes: no rows, at once
CREATE TABLE q (id INTEGER PRIMARY KEY, a INT, b INT, s TEXT);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM g WHERE i<300) INSERT INTO q SELECT i, i%11, i%7, 'w'||(i%15) FROM g;
SELECT count(*) FROM q t0, q t1, q t2 WHERE (t1.b = 5 AND t1.s = 'x' AND t0.a > 1) OR (t2.b = 2 AND t1.b = 5 AND t1.s = 'x');
SELECT count(*) FROM q t0, q t1, q t2, q t3 WHERE (5 = t1.b AND 5 = t1.s AND t0.a > 1) OR (t3.a IN (SELECT a FROM q) AND 5 = t1.b AND 5 = t1.s);
SELECT t0.id, t1.id FROM q t0, q t1 LEFT JOIN q t2 ON t2.id = t0.id AND t2.s = 'x' WHERE (t1.b = 5 AND t1.s = 5 AND t0.a > 1) OR (t0.b = 2 AND t1.b = 5 AND t1.s = 5);
SELECT count(*), min(s) FROM q WHERE 5 < s AND s <> 7;
SELECT count(*) FROM q a JOIN q b ON a.s > 5 AND b.s > a.s WHERE 'w9' > b.s AND b.s IS NOT 3;
SELECT count(*) FROM q WHERE s < 5 OR s = 0 OR s >= -1;
