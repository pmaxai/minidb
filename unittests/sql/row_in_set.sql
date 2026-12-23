-- (a, b) IN (SELECT …): a set of the rows from the second time on that they are tested; NULLs, affinities, collations, many equal rows.
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b TEXT, c);
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 400) INSERT INTO t SELECT v, nullif(v % 20, 3), CASE v % 30 WHEN 5 THEN NULL ELSE 'k' || v % 30 END, CASE v % 2 WHEN 0 THEN v % 20 ELSE v % 20 || '' END FROM g;
SELECT count(*), sum(id) FROM t WHERE (a, id) IN (SELECT a, max(id) FROM t GROUP BY a);
SELECT count(*), sum(id) FROM t WHERE (a, b) IN (SELECT a, b FROM t WHERE id < 30);
SELECT count(*), sum(id) FROM t WHERE (a, b) NOT IN (SELECT a, b FROM t WHERE id < 30 AND a IS NOT NULL AND b IS NOT NULL);
SELECT count(*), sum(id) FROM t WHERE (a, b) NOT IN (SELECT a, b FROM t WHERE id < 30);
SELECT id, (a, b) IN (SELECT a, b FROM t WHERE id < 26) AS x FROM t WHERE id IN (3, 5, 23, 24, 27, 43, 63, 65, 84, 85) ORDER BY id;
SELECT count(*) FROM t WHERE (a, c) IN (SELECT c, a FROM t);
SELECT count(*) FROM t WHERE (c, b) IN (SELECT a, upper(b) COLLATE NOCASE FROM t WHERE id < 60);
SELECT count(*) FROM t x WHERE (x.a, x.b) IN (SELECT y.a, y.b FROM t y WHERE y.id > x.id);
SELECT count(*) FROM t WHERE (a, 1) IN (SELECT 4, 1 FROM t);
SELECT count(*) FROM t WHERE b IN (SELECT CASE WHEN id > 5 THEN 'k1' END FROM t);
SELECT count(*) FROM t WHERE (SELECT a, b FROM t z WHERE z.id = t.id) IN (SELECT a, b FROM t WHERE id < 30);
