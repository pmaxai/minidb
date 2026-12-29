-- Rows without ORDER BY come as SQLite's plan has them: a bound with a subquery inside is one of an index,
-- and `id IS NOT NULL` names no table
CREATE TABLE t(id INTEGER PRIMARY KEY, day INT, b TEXT, x INT NOT NULL);
INSERT INTO t VALUES (1, 9, 'c', 3), (2, 4, 'a', 1), (3, 7, 'b', 2), (4, 8, 'a', 5), (5, 2, 'd', 4), (6, 7, 'c', 1), (7, 5, 'e', 2);
CREATE INDEX t_day ON t(day);
CREATE TABLE u(id INTEGER PRIMARY KEY, x INT, n INT);
INSERT INTO u VALUES (1, 2, 5), (2, 1, 6), (3, 4, 7), (4, 2, 8), (5, 3, 9);
SELECT id, b FROM t WHERE day >= (SELECT max(day) FROM t) - 5;
SELECT id, b FROM t WHERE day > (SELECT avg(day) FROM t) + 0.5;
SELECT id, b FROM t WHERE day BETWEEN (SELECT min(day) FROM t) + 1 AND (SELECT max(day) FROM t) - 1;
SELECT id, b FROM t WHERE day <= (SELECT n FROM u WHERE id = 1) + (SELECT 2) AND b <> 'e';
SELECT id, b FROM t WHERE day >= coalesce((SELECT NULL), 5) AND x < 5;
SELECT t.id, u.id FROM t JOIN u ON u.x = t.x WHERE NOT EXISTS (SELECT 1 FROM u WHERE n = 1) OR u.id IS NOT NULL;
SELECT t.id, u.id FROM t JOIN u ON u.x = t.x WHERE NOT EXISTS (SELECT 1 FROM u WHERE n = 1) OR u.n IS NOT NULL;
SELECT t.id, u.id FROM u JOIN t ON u.x = t.x WHERE NOT EXISTS (SELECT 1 FROM u WHERE n = 1) OR t.x IS NOT NULL;
SELECT t.id, u.id FROM t, u WHERE t.day = u.n - (SELECT 1) AND u.id < (SELECT 2) + 3;
