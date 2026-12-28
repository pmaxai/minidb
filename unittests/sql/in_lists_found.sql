-- Rows found by a list of values pass it without another test (ixterms.c
-- make_values), the values themselves are copied in one loop where the
-- subquery's rows come from an index (scan.c scan_column), and a query that
-- runs for each row makes the list of a constant set once (coltree_make.c).
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b TEXT, r REAL, n);
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 6000) INSERT INTO t SELECT i, CASE WHEN i % 11 = 0 THEN NULL ELSE i * 7 % 500 END, 'k' || (i % 300), i % 40 / 2.0, CASE i % 4 WHEN 0 THEN i % 50 WHEN 1 THEN (i % 50) || '' WHEN 2 THEN i % 50 + 0.5 END FROM s;
CREATE INDEX ta ON t (a, id);
CREATE INDEX tb ON t (b);
CREATE INDEX tr ON t (r);
CREATE INDEX tn ON t (n);
CREATE TABLE u (k INT, v, w TEXT);
CREATE INDEX uk ON u (k);
INSERT INTO u VALUES (1, 3, 'k5'), (1, 3.0, 'k5'), (1, NULL, NULL), (1, '7', 'K7'), (1, 12.5, '9'), (2, 40, 'k299'), (2, 41, 'k0'), (3, NULL, NULL), (4, 9223372036854775807, ''), (4, 1e300, '1');
SELECT count(*), sum(id) FROM t WHERE a IN (SELECT v FROM u WHERE k = 1);
SELECT count(*), sum(id) FROM t WHERE a IN (3, 3.0, NULL, '7', 12.5);
SELECT count(*), sum(id) FROM t WHERE b IN (SELECT w FROM u WHERE k = 1);
SELECT count(*), sum(id) FROM t WHERE b IN (SELECT v FROM u WHERE k = 1);
SELECT count(*), sum(id) FROM t WHERE r IN (SELECT v FROM u WHERE k = 1);
SELECT count(*), sum(id) FROM t WHERE n IN (SELECT v FROM u WHERE k = 1);
SELECT count(*), sum(id) FROM t WHERE n IN (SELECT w FROM u WHERE k = 1);
SELECT count(*), sum(id) FROM t WHERE id IN (SELECT v FROM u WHERE k = 1);
SELECT count(*), sum(id) FROM t WHERE id IN (SELECT v FROM u WHERE k = 4);
SELECT count(*), sum(id) FROM t WHERE id IN (SELECT v FROM u WHERE k = 3);
SELECT count(*), sum(id) FROM t WHERE a IN (SELECT v FROM u WHERE k = 1) AND r > 5;
SELECT count(*), sum(id) FROM t WHERE a NOT IN (SELECT v FROM u WHERE k = 2);
SELECT count(*), sum(id) FROM t WHERE id IN (SELECT id FROM t WHERE a = 14) AND b <> 'k2';
SELECT count(*), sum(a) FROM t WHERE id IN (SELECT id FROM t WHERE a BETWEEN 10 AND 200);
SELECT count(*), sum(a) FROM t WHERE a IN (SELECT a FROM t WHERE b = 'k7');
SELECT id FROM t WHERE a IN (SELECT v FROM u WHERE k = 2) ORDER BY id DESC LIMIT 4;
SELECT id FROM t WHERE id IN (SELECT id FROM t WHERE b IN ('k1', 'k2')) ORDER BY r, id LIMIT 5;
SELECT u.k, (SELECT count(*) FROM t WHERE t.id IN (SELECT id FROM t WHERE a BETWEEN 10 AND 300) AND t.r < u.k * 4) FROM u;
SELECT u.k, (SELECT count(*) FROM t WHERE t.a IN (SELECT a FROM t WHERE b >= 'k2') AND t.id % 7 = u.k) FROM u;
SELECT u.k, (SELECT count(*) FROM t WHERE t.a NOT IN (SELECT a FROM t WHERE b >= 'k2' AND a IS NOT NULL) AND t.id % 7 = u.k) FROM u;
SELECT u.k, (SELECT count(*) FROM t WHERE t.a NOT IN (SELECT a FROM t WHERE b >= 'k2') AND t.id % 7 = u.k) FROM u;
