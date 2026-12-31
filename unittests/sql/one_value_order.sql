-- d = 2 with a number of a column or a CAST finds several texts: ORDER BY d counts
CREATE TABLE t(id INTEGER PRIMARY KEY, c REAL, d TEXT);
INSERT INTO t(c, d) VALUES (1.0, '2'), (1.0, '2.0'), (3, '3'), (1, '3'), (2, '2');
CREATE TABLE u(id INTEGER PRIMARY KEY, k INT);
INSERT INTO u(k) VALUES (2),(3),(4);
SELECT d FROM t WHERE d = 2 ORDER BY d DESC;
SELECT o.id, (SELECT x.d FROM t x WHERE o.k = x.d ORDER BY x.d DESC LIMIT 1) FROM u o ORDER BY o.id;
SELECT o.id, (SELECT x.d FROM t x WHERE o.k = x.d ORDER BY x.d DESC, x.id LIMIT 1) FROM u o ORDER BY o.id;
SELECT o.id, (SELECT group_concat(d) FROM (SELECT x.d FROM t x WHERE o.k = x.d ORDER BY x.d DESC)) FROM u o ORDER BY o.id;
SELECT o.id, (SELECT x.d FROM (SELECT DISTINCT d FROM t) x WHERE o.k = x.d ORDER BY x.d DESC LIMIT 1) FROM u o ORDER BY o.id;
SELECT o.id, (SELECT x.d FROM (SELECT DISTINCT d FROM t) x WHERE o.k = x.d ORDER BY x.d DESC) FROM u o ORDER BY o.id;
SELECT o.id, (SELECT x.d FROM (SELECT DISTINCT d FROM t) x WHERE o.k + 0 = x.d ORDER BY x.d DESC LIMIT 1) FROM u o ORDER BY o.id;
SELECT x.d FROM (SELECT DISTINCT d FROM t) x WHERE x.d = 2 ORDER BY x.d DESC LIMIT 1;
SELECT x.d FROM (SELECT DISTINCT d FROM t) x WHERE x.d = CAST(2 AS INT) ORDER BY x.d DESC LIMIT 1;
SELECT x.d, u.k FROM u, (SELECT DISTINCT d FROM t) x WHERE x.d = u.k ORDER BY u.k, x.d DESC;
SELECT x.d FROM t x WHERE x.d = CAST(2 AS INT) ORDER BY x.d DESC LIMIT 1;
CREATE INDEX td ON t(d);
SELECT o.id, (SELECT x.d FROM t x WHERE o.k = x.d ORDER BY x.d DESC LIMIT 1) FROM u o ORDER BY o.id;
SELECT x.d FROM t x WHERE x.d = CAST(2 AS INT) ORDER BY x.d DESC LIMIT 1;
