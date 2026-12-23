-- Recursions run without a query per row (cte.c): plain expressions are
-- evaluated directly, joins run for many rows of the queue at once; rows
-- and their order stay SQLite's.
CREATE TABLE emp(id INTEGER PRIMARY KEY, boss INT, name TEXT, w INT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i < 500) INSERT INTO emp SELECT i, i/3, 'e'||i, i%7 FROM n;
CREATE INDEX emp_boss ON emp(boss);
WITH RECURSIVE t(id, lvl) AS (SELECT 1, 0 UNION ALL SELECT emp.id, lvl+1 FROM emp JOIN t ON emp.boss = t.id) SELECT count(*), sum(id), max(lvl) FROM t;
WITH RECURSIVE t(id, lvl) AS (SELECT 2, 0 UNION ALL SELECT emp.id, lvl+1 FROM emp JOIN t ON emp.boss = t.id) SELECT * FROM t LIMIT 20;
WITH RECURSIVE t(id, path) AS (SELECT 1, 'e1' UNION ALL SELECT e.id, path||'/'||e.name FROM t, emp e WHERE e.boss = t.id AND e.w <> 2 ORDER BY 2) SELECT * FROM t LIMIT 12;
WITH RECURSIVE t(id, w) AS (SELECT 1, 0 UNION SELECT e.w, t.w + 1 FROM t JOIN emp e ON e.id = t.id * 7 WHERE t.w < 30) SELECT * FROM t;
WITH RECURSIVE t(id, n) AS (SELECT id, 0 FROM emp WHERE id < 4 UNION ALL SELECT e.id, (SELECT count(*) FROM emp x WHERE x.boss = e.id) FROM t LEFT JOIN emp e ON e.boss = t.id AND e.w < 5 WHERE t.id < 60 LIMIT 40 OFFSET 5) SELECT * FROM t;
WITH RECURSIVE up(id, boss) AS (SELECT id, boss FROM emp WHERE id = 499 UNION ALL SELECT e.id, e.boss FROM emp e JOIN up ON e.id = up.boss) SELECT group_concat(id) FROM up;
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i < 1200000) SELECT count(*), sum(i) FROM n;
WITH RECURSIVE s(w, rest) AS (SELECT '', 'one,two,,three,' UNION ALL SELECT substr(rest, 1, instr(rest, ',') - 1), substr(rest, instr(rest, ',') + 1) FROM s WHERE rest <> '') SELECT w FROM s;
WITH RECURSIVE a(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM a WHERE x < 5 UNION ALL SELECT x*10 FROM a WHERE x < 4) SELECT * FROM a;
WITH RECURSIVE a(x) AS (SELECT 9223372036854775800 UNION ALL SELECT abs(x)+1 FROM a) SELECT * FROM a LIMIT 9;
WITH RECURSIVE a(x) AS (SELECT 1 UNION ALL SELECT nope FROM a) SELECT * FROM a LIMIT 9;
WITH RECURSIVE a(x) AS (SELECT 1 UNION ALL SELECT x, x FROM a) SELECT * FROM a LIMIT 9;
