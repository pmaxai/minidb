-- SELECT * over a view with a join, one of whose columns is a correlated
-- subquery: from 512 rows on the join copied only the columns that it knew
-- to be read, and the subquery had NULL in place of the others.
CREATE TABLE o (id INTEGER PRIMARY KEY, g INT, i INT, a TEXT, b TEXT, c REAL, d INT);
CREATE TABLE u (id INTEGER PRIMARY KEY, name TEXT);
CREATE TABLE t (i INT, w INT);
INSERT INTO o WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 700) SELECT i, i % 7, i % 11, 'a' || i, 'b', i / 2.0, -i FROM n;
INSERT INTO u VALUES (1, 'one'), (2, 'two'), (3, 'three'), (4, 'four');
INSERT INTO t VALUES (0, 5), (1, 6), (1, 7), (3, 8), (3, 9), (3, 10);
CREATE VIEW v AS SELECT o.id, u.name, (SELECT count(*) FROM t WHERE t.i = o.g) AS x FROM o LEFT JOIN u ON u.id = o.i;
SELECT * FROM v WHERE id > 690;
SELECT * FROM (SELECT o.id AS c0, (SELECT count(*) FROM t WHERE t.i = o.g) AS x FROM o LEFT JOIN u ON u.id = o.i) WHERE c0 <> 386 LIMIT 9;
SELECT * FROM (SELECT o.id AS c0, (SELECT count(*) FROM t WHERE t.i = o.g) AS x FROM o LEFT JOIN u ON u.id = o.i);
SELECT sum(x), count(x), count(name) FROM v;
SELECT sum(x), count(x) FROM (SELECT * FROM v ORDER BY id DESC);
SELECT * FROM (SELECT o.id, (SELECT group_concat(w) FROM t WHERE t.i = o.g) AS x, o.i + 0 AS y FROM o LEFT JOIN u ON u.id = o.i) WHERE id > 693;
SELECT * FROM (SELECT o.id, u.name, (SELECT max(w) FROM t WHERE t.i = o.g AND t.w > o.i) AS x FROM o JOIN u ON u.id = o.i) ORDER BY id DESC LIMIT 5;
SELECT q.* FROM (SELECT o.id, EXISTS (SELECT 1 FROM t WHERE t.i = o.g) AS x, u.name FROM o LEFT JOIN u ON u.id = o.i) q WHERE q.id % 100 = 3;
