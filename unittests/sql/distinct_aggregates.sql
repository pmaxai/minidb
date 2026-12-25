-- DISTINCT aggregates: a group's first values are looked through one by one, more go into a set.
CREATE TABLE t(g INT, x, n TEXT COLLATE NOCASE, y REAL);
WITH RECURSIVE s(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM s WHERE i < 3000)
INSERT INTO t SELECT i % 7, CASE i % 5 WHEN 0 THEN i % 40 WHEN 1 THEN (i % 40) + 0.0 WHEN 2 THEN 'a' || (i % 23) WHEN 3 THEN NULL ELSE (i % 9) + 0.5 END,
  CASE i % 3 WHEN 0 THEN 'A' ELSE 'a' END || (i % (2 + i % 7 * 5)), i % (1 + i % 7 * 6) FROM s;
INSERT INTO t VALUES (8, '', '', 1), (8, x'', '', 1), (8, '', NULL, 1.5), (8, x'', 'é', NULL), (8, 1, 'É', 2), (8, '1', 'é', 2);
SELECT g, count(DISTINCT x), count(DISTINCT n), count(DISTINCT y), sum(DISTINCT y), avg(DISTINCT y) FROM t GROUP BY g ORDER BY g;
SELECT g, group_concat(DISTINCT n) FROM t WHERE g IN (0, 1, 2, 3, 8) GROUP BY g ORDER BY g;
SELECT count(DISTINCT x), count(DISTINCT n), count(DISTINCT n COLLATE BINARY), sum(DISTINCT g), min(DISTINCT y), max(DISTINCT x) FROM t;
SELECT g, count(DISTINCT x || n), count(DISTINCT x) FILTER (WHERE y > 3) FROM t GROUP BY g HAVING count(DISTINCT y) > 6 ORDER BY g;
SELECT a.n, count(DISTINCT b.x), count(*) FROM t a JOIN t b ON b.n = a.n WHERE a.g = 1 AND b.y < 9 GROUP BY a.n ORDER BY a.n;
SELECT DISTINCT count(DISTINCT x) FROM t GROUP BY g, y ORDER BY 1;
