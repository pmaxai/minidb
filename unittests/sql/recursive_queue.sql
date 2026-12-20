-- WITH RECURSIVE as SQLite's queue (cte.c): ORDER BY of the recursive
-- select (depth-first / breadth-first, ties first in first out), LIMIT and
-- OFFSET inside, several initial and recursive cores, UNION, and an outer
-- LIMIT that ends a recursion that would not end by itself.
CREATE TABLE org (name TEXT PRIMARY KEY, boss TEXT);
INSERT INTO org VALUES ('Alice', NULL), ('Bob', 'Alice'), ('Cindy', 'Alice'), ('Dave', 'Bob'), ('Emma', 'Bob'), ('Fred', 'Cindy'), ('Gail', 'Cindy');
WITH RECURSIVE u(name, level) AS (VALUES ('Alice', 0) UNION ALL SELECT org.name, u.level + 1 FROM org JOIN u ON org.boss = u.name ORDER BY 2) SELECT substr('..........', 1, level * 3) || name FROM u;
WITH RECURSIVE u(name, level) AS (VALUES ('Alice', 0) UNION ALL SELECT org.name, u.level + 1 FROM org JOIN u ON org.boss = u.name ORDER BY 2 DESC) SELECT substr('..........', 1, level * 3) || name FROM u;
WITH RECURSIVE u(name, level) AS (VALUES ('Alice', 0) UNION ALL SELECT org.name, u.level + 1 FROM org JOIN u ON org.boss = u.name ORDER BY 2 DESC LIMIT 4) SELECT name FROM u;
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c LIMIT 10 OFFSET 3) SELECT x FROM c;
WITH RECURSIVE c(x) AS (VALUES (5) UNION ALL SELECT x - 1 FROM c WHERE x > 0 ORDER BY 1 LIMIT 3 OFFSET 1) SELECT x FROM c;
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c) SELECT x FROM c LIMIT 5;
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c) SELECT x * 10 FROM c WHERE x % 3 = 0 LIMIT 4 OFFSET 1;
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x * 2 FROM c WHERE x < 1000 UNION ALL SELECT x * 3 FROM c WHERE x < 1000) SELECT count(*), sum(x) FROM c;
WITH RECURSIVE c(x) AS (SELECT 1 UNION SELECT x * 2 FROM c WHERE x < 1000 UNION SELECT x * 3 FROM c WHERE x < 1000) SELECT count(*), sum(x) FROM c;
WITH RECURSIVE c(x) AS (VALUES (1) UNION ALL VALUES (2) UNION ALL SELECT x + 10 FROM c WHERE x < 30) SELECT x FROM c;
WITH RECURSIVE t(x, d) AS (SELECT 'r', 0 UNION ALL SELECT x || s.ch, d + 1 FROM t, (SELECT 'b' AS ch UNION ALL SELECT 'a' UNION ALL SELECT 'c') AS s WHERE d < 2 ORDER BY 2 DESC) SELECT group_concat(x, ' ') FROM t;
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 5 ORDER BY x DESC) SELECT x FROM c;
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c LIMIT 0) SELECT count(*) FROM c;
