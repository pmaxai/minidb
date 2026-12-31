-- unlikely(), likely() and likelihood() tell the planner how many rows a condition leaves: which index, and so the order of rows
CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, b TEXT, c REAL, d, e TEXT COLLATE NOCASE);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM g WHERE i<120) INSERT INTO t SELECT i, CASE WHEN i % 4 THEN (i * 37) % 11 END, 'k' || (i % 5), i, i, 'x' FROM g;
CREATE INDEX ix ON t(a, b);
SELECT id, b FROM t WHERE unlikely(a IS NOT NULL) LIMIT 5;
SELECT id, b FROM t WHERE a IS NOT NULL LIMIT 5;
SELECT id, b FROM t WHERE likely(a IS NOT NULL) LIMIT 5;
SELECT id, b FROM t WHERE likelihood(a IS NOT NULL, 0.1) LIMIT 5;
SELECT id, b FROM t WHERE unlikely(a > 3) LIMIT 5;
SELECT id, c FROM t WHERE unlikely(a IS NOT NULL) LIMIT 5;
SELECT id FROM t WHERE unlikely(a IS NOT NULL) AND e = 'x' LIMIT 5;
SELECT id, c FROM t WHERE a IS NOT NULL LIMIT 5;
SELECT id, c FROM t WHERE unlikely(a > 3) LIMIT 5;
SELECT id, c FROM t WHERE likely(a > 3) LIMIT 5;
SELECT id, c FROM t WHERE likelihood(a = 3, 0.9) AND unlikely(b = 'k1') LIMIT 5;
SELECT id FROM t WHERE unlikely(a BETWEEN 2 AND 5) LIMIT 5;
