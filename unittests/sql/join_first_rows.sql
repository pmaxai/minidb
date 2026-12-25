-- Joins of tables with more than 4096 rows: the first rows of one table lead
-- (lead.c), or the loops run in another order and the rows are sorted (joinown.c)
CREATE TABLE u(id INTEGER PRIMARY KEY, name TEXT, team INT);
CREATE TABLE p(id INTEGER PRIMARY KEY, uid INT, at INT, title TEXT);
CREATE TABLE c(id INTEGER PRIMARY KEY, pid INT, body TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 5000) INSERT INTO u SELECT i, 'user ' || i, i % 11 FROM n;
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 9000) INSERT INTO p SELECT i, CASE WHEN i % 7 THEN i * 31 % 5003 END, i / 3, 'post ' || (i * 7919 % 9000) FROM n;
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 12000) INSERT INTO c SELECT i, i * 17 % 9001, 'body ' || i FROM n;
CREATE INDEX p_uid ON p(uid);
CREATE INDEX c_pid ON c(pid);
-- rows equal in the first term go on in the next ones
SELECT p.id, p.at, u.name FROM p JOIN u ON u.id = p.uid ORDER BY p.at DESC, u.team, p.id LIMIT 7;
SELECT p.id, u.name FROM p LEFT JOIN u ON u.id = p.uid ORDER BY p.at, u.id DESC, p.id LIMIT 5 OFFSET 3;
SELECT p.id, u.name FROM p JOIN u ON u.id = p.uid ORDER BY p.title, p.id LIMIT 4;
-- too few come through the first rows
SELECT p.id, u.id FROM p JOIN u ON u.id = p.uid WHERE u.team = 3 AND p.id % 5 = 1 ORDER BY p.at DESC, p.id LIMIT 6;
SELECT p.id, u.id FROM p JOIN u ON u.id = p.uid WHERE u.id + p.id = 3000 ORDER BY p.at DESC, p.id LIMIT 6;
-- groups of one row each
SELECT p.id, count(c.id), max(c.id) FROM p LEFT JOIN c ON c.pid = p.id GROUP BY p.id ORDER BY p.at DESC, p.id DESC LIMIT 5;
SELECT p.id, count(c.id) FROM p LEFT JOIN c ON c.pid = p.id GROUP BY p.id ORDER BY p.id DESC LIMIT 3;
SELECT u.id, count(p.id), sum(p.id) FROM u LEFT JOIN p ON p.uid = u.id GROUP BY u.id LIMIT 4 OFFSET 2;
SELECT u.id, count(p.id) AS n FROM u JOIN p ON p.uid = u.id GROUP BY u.id HAVING n > 1 AND u.team = 5 ORDER BY u.name, u.id LIMIT 5;
-- a condition on the table that is looked up leaves few rows
SELECT p.id, p.title, u.name FROM p JOIN u ON u.id = p.uid WHERE u.name LIKE '%77';
SELECT c.id, p.title FROM c JOIN p ON p.id = c.pid WHERE p.title LIKE '%99' AND p.at < 900 ORDER BY c.id;
SELECT c.id, p.id, u.id FROM c JOIN p ON p.id = c.pid JOIN u ON u.id = p.uid WHERE u.name = 'user 4444' OR u.name = 'user 31' ORDER BY p.at DESC LIMIT 5;
SELECT p.id, u.name FROM p LEFT JOIN u ON u.id = p.uid AND u.name LIKE '%99' WHERE p.id < 200 AND u.id IS NOT NULL;
SELECT count(*) FROM (SELECT p.id FROM p JOIN u ON u.id = p.uid WHERE u.name LIKE '%7' LIMIT 100);
