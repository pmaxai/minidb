-- ORDER BY d DESC over a partial index, after a query that made an index of
-- our own on d: walked backwards once, not twice.
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, c REAL, d);
INSERT INTO t WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 300) SELECT i, i % 7, CASE WHEN i % 5 THEN i END, CASE WHEN i % 31 = 0 THEN NULL ELSE (i * 7919) % 1009 - 500 END FROM n;
CREATE TABLE s (id INTEGER PRIMARY KEY, a INT);
CREATE INDEX i3 ON t(d) WHERE a IN (1, 2);
SELECT o.id, x.id FROM s o LEFT JOIN t x ON x.a % 5 = o.a AND x.d = 84945 AND x.c IS NOT NULL AND x.a > 2;
SELECT id, d FROM t WHERE a IN (1, 2) ORDER BY d DESC LIMIT 50;
SELECT id, d FROM t WHERE a IN (1, 2) ORDER BY d DESC LIMIT 4;
SELECT id, d FROM t WHERE a IN (1, 2) ORDER BY d DESC;
SELECT id, d FROM t WHERE a IN (1, 2) ORDER BY d LIMIT 5;
