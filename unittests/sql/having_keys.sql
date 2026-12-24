-- HAVING on GROUP BY terms: rows of other groups are not read, their sums cannot overflow
CREATE TABLE t(id INTEGER PRIMARY KEY, k INTEGER, c TEXT COLLATE NOCASE, x, big INTEGER);
INSERT INTO t VALUES (1, 1, 'a', 1, 5), (2, 1, 'A', 1.0, 6), (3, 2, 'b', '1', 4611686018427387904), (4, 2, 'B', NULL, 4611686018427387904), (5, NULL, NULL, 'z', 7), (6, NULL, 'a', 2, 8);
CREATE INDEX tk ON t(k);
SELECT k, sum(big) FROM t GROUP BY k HAVING k = 1;
SELECT k, sum(big) FROM t GROUP BY k HAVING k IS NOT 2 AND count(*) > 1;
SELECT k, sum(big) FROM t GROUP BY k HAVING count(*) > 1;
SELECT k AS g, sum(big) FROM t GROUP BY g HAVING g IS NULL;
SELECT k % 2 AS odd, sum(big) FROM t GROUP BY 1 HAVING odd = 1;
SELECT lower(c), count(*) FROM t GROUP BY c HAVING c = 'A' COLLATE BINARY OR c = 'b';
SELECT x, count(*) FROM t GROUP BY x HAVING x = 1;
EXPLAIN QUERY PLAN SELECT k, sum(big) FROM t GROUP BY k HAVING k = 1 AND count(*) > 1;
SELECT u.k, (SELECT count(*) || '/' || max(id) FROM t GROUP BY t.k HAVING t.k = u.k) FROM t u ORDER BY u.id;
SELECT k, count(*), sum(count(*)) OVER () FROM t GROUP BY k HAVING k > 0;
