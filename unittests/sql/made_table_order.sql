-- The rows of a subquery's one table that is made for it (DISTINCT, LIMIT, a
-- view, WITH …) come by the columns read where SQLite looks them up in an
-- automatic index: group_concat and LIMIT show it.
CREATE TABLE o (id INTEGER PRIMARY KEY, x INT);
CREATE TABLE t (id INTEGER PRIMARY KEY, k INT, name TEXT, z INT);
INSERT INTO o VALUES (1, 1), (2, 2), (3, 3), (4, 1);
INSERT INTO t VALUES (1, 1, 'zed', 5), (2, 2, 'bob', 4), (3, 1, 'amy', 9), (4, 1, 'kim', 1), (5, 2, 'al', 7), (6, 3, 'x', 2);
SELECT o.id, (SELECT group_concat(name) FROM t WHERE t.k = o.x) FROM o;
SELECT o.id, (SELECT group_concat(name) FROM (SELECT * FROM t LIMIT 100) y WHERE y.k = o.x) FROM o;
SELECT o.id, (SELECT name FROM (SELECT * FROM t LIMIT 100) y WHERE y.k = o.x LIMIT 1) FROM o;
SELECT o.id, (SELECT group_concat(name) FROM (SELECT * FROM t LIMIT 100) y WHERE y.k = o.x) FROM o WHERE o.id = 1;
WITH y AS (SELECT DISTINCT k, name, z FROM t) SELECT o.id, (SELECT group_concat(z) FROM y WHERE y.k = o.x) FROM o;
WITH y AS MATERIALIZED (SELECT k, name, z FROM t) SELECT o.id, (SELECT group_concat(name) FROM y WHERE y.k = 1) FROM o;
SELECT o.id, (SELECT group_concat(z) FROM (SELECT k, name, z FROM t UNION ALL SELECT 1, 'b', 8) y WHERE y.k = o.x) FROM o;
SELECT o.id, (SELECT z FROM (SELECT k, name, z FROM t UNION ALL SELECT 1, 'b', 8) y WHERE y.k = 1 LIMIT 1 OFFSET 1) FROM o;
CREATE VIEW v AS SELECT DISTINCT k, name, z FROM t;
SELECT o.id, (SELECT group_concat(z) FROM v AS y WHERE y.k = o.x) FROM o;
SELECT o.id, (SELECT group_concat(rn) FROM (SELECT k, row_number() OVER (ORDER BY name) AS rn, z FROM t) y WHERE y.k = o.x) FROM o;
SELECT group_concat(z) FROM (SELECT DISTINCT k, name, z FROM t) y WHERE y.k = 1;
