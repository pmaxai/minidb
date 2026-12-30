-- groups and DISTINCT by reals, by texts and pairs, one row more or less; subqueries of which only the number of rows is asked
CREATE TABLE g (id INTEGER PRIMARY KEY, u INT, at TEXT, r REAL, n);
WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 40000) INSERT INTO g SELECT i, i * 7919 % 5000, printf('2024-%02d-%02d', i * 31 % 12 + 1, i * 17 % 28 + 1), i % 700 / 8.0, CASE i % 5 WHEN 0 THEN i % 9 WHEN 1 THEN (i % 9) * 1.0 WHEN 2 THEN CAST(i % 9 AS TEXT) WHEN 3 THEN NULL ELSE 0.1 * (i % 9) END FROM c;
CREATE INDEX g_u ON g (u, at);
SELECT count(*), sum(c) FROM (SELECT r, count(*) AS c FROM g GROUP BY r);
SELECT r, count(*), min(id), max(n) FROM g GROUP BY r HAVING count(*) > 57 ORDER BY 2 DESC, 1 LIMIT 4;
SELECT n, typeof(n), count(*) FROM g GROUP BY n ORDER BY 3 DESC, 1 LIMIT 12;
SELECT count(*) FROM (SELECT DISTINCT at, r FROM g);
SELECT count(*) FROM (SELECT DISTINCT n FROM g);
SELECT count(*) FROM (SELECT DISTINCT at || n FROM g WHERE id > 20);
SELECT count(*), 5 FROM (SELECT u, max(at) FROM g GROUP BY u HAVING count(*) > 7) x WHERE 1;
SELECT count(*) FROM (SELECT * FROM g UNION SELECT id + 39990, u, at, r, n FROM g);
SELECT count(*), a.id FROM (SELECT DISTINCT r FROM g WHERE id < 3) x JOIN g a ON a.id < 4 GROUP BY a.id;
WITH x AS (SELECT DISTINCT u, at FROM g) SELECT count(*) FROM x;
WITH x AS (SELECT DISTINCT u, at FROM g) SELECT count(*), max(at) FROM x;
SELECT count(*), sum(x.id) FROM (SELECT id, count(*) OVER () FROM g WHERE id < 6000) x;
SELECT count(x.rowid IS NULL) FROM (SELECT DISTINCT r FROM g WHERE id < 3) x;
SELECT DISTINCT r FROM g WHERE id % 100 = 0 LIMIT 3;
SELECT count(*), sum(v = v * 1) FROM (SELECT DISTINCT r AS v FROM g ORDER BY id);
-- a join whose second table is found by two columns: its order is nobody's
SELECT count(*), sum(b.id - a.id) FROM g a JOIN g b ON b.u = a.u AND b.at > a.at;
SELECT count(*), min(a.id), max(b.id) FROM g a JOIN g b ON b.u = a.u AND b.at > date(a.at, '+30 days') WHERE a.r < 60;
SELECT a.at < '2024-06', count(*) FROM g a LEFT JOIN g b ON b.u = a.u AND b.at > a.at WHERE b.id IS NULL GROUP BY 1;
SELECT a.id, b.id FROM g a JOIN g b ON b.u = a.u AND b.at > a.at LIMIT 3;
-- a parent's groups of its children's rows
CREATE TABLE p (id INTEGER PRIMARY KEY, name TEXT);
INSERT INTO p SELECT id, 'p' || (id % 77) FROM g WHERE id <= 4990;
SELECT p.id, p.name, count(*), sum(g.id) FROM p JOIN g ON g.u = p.id GROUP BY p.id ORDER BY 4 DESC LIMIT 3;
SELECT p.name, count(*) FROM p JOIN g ON g.u = p.id GROUP BY p.name ORDER BY 2 DESC, 1 LIMIT 3;
SELECT count(*), sum(c) FROM (SELECT p.id, count(*) AS c FROM p JOIN g ON g.u = p.id GROUP BY p.id);
SELECT p.name, count(*), avg(g.r) FROM g JOIN p ON p.id = g.u WHERE g.id < 9000 GROUP BY p.name ORDER BY 2, 1 LIMIT 3;
