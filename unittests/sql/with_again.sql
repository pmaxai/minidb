-- Subqueries with WITH tables, once per row of the query around them
CREATE TABLE n(id INTEGER PRIMARY KEY, par INT, name TEXT, tags TEXT);
INSERT INTO n VALUES (1, NULL, 'root', 'a,b'), (2, 1, 'left', 'c'), (3, 1, 'right', ''), (4, 2, 'leaf', 'a,b,c'), (5, 4, 'end', 'x,y'), (6, 3, 'other', NULL);
CREATE INDEX n_par ON n(par);
SELECT id, (WITH RECURSIVE up(id, par, d) AS (SELECT n.id, n.par, 0 UNION ALL SELECT x.id, x.par, d + 1 FROM up JOIN n x ON x.id = up.par) SELECT group_concat(name, '/') FROM (SELECT x.name FROM up JOIN n x ON x.id = up.id ORDER BY d DESC)) AS path FROM n;
SELECT id, (WITH RECURSIVE dn(id) AS (SELECT n.id UNION SELECT x.id FROM dn JOIN n x ON x.par = dn.id) SELECT count(*) - 1 FROM dn) AS below FROM n;
SELECT id, (WITH RECURSIVE t(a, rest) AS (SELECT '', n.tags || ',' UNION ALL SELECT substr(rest, 1, instr(rest, ',') - 1), substr(rest, instr(rest, ',') + 1) FROM t WHERE rest <> '') SELECT count(*) FROM t WHERE a > '') AS tags FROM n;
SELECT id, (WITH RECURSIVE r(i) AS (SELECT n.id UNION ALL SELECT i + 1 FROM r) SELECT i FROM r WHERE i % 4 = 0 LIMIT 1) AS up4 FROM n;
SELECT id, (WITH RECURSIVE r(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM r WHERE i < n.id) SELECT sum(i) FROM r) AS sums FROM n;
SELECT id, (WITH RECURSIVE r(i) AS (SELECT n.id UNION ALL SELECT i + 1 FROM r ORDER BY 1 DESC LIMIT 3) SELECT group_concat(i) FROM r) FROM n;
SELECT n.id, (WITH RECURSIVE w(id, d) AS (SELECT id, 0 FROM n x WHERE x.par = n.id UNION ALL SELECT x.par, d + 1 FROM w JOIN n x ON x.id = w.id WHERE x.par IS NOT NULL) SELECT count(*) FROM n x WHERE EXISTS (SELECT 1 FROM w WHERE w.id = x.id)) FROM n;
SELECT id, (WITH w AS (SELECT x.id, x.name FROM n x WHERE x.par = n.id) SELECT count(*) || ' ' || coalesce(max(name), '-') FROM w) FROM n;
SELECT id, (WITH w AS (SELECT x.id FROM n x WHERE x.par = n.id), z(c) AS (SELECT count(*) FROM w) SELECT c FROM z) FROM n;
SELECT id, (WITH w AS (SELECT x.id FROM n x WHERE x.par = n.id) SELECT count(*) FROM w a, w b WHERE a.id <= b.id) FROM n;
SELECT id, (SELECT max(v) FROM (SELECT n.par AS v UNION ALL VALUES (n.id * 2), (5))) FROM n;
SELECT id FROM n WHERE id IN (WITH w AS (SELECT x.par AS p FROM n x WHERE x.id > n.id) SELECT p FROM w) ORDER BY id;
UPDATE n SET tags = (WITH RECURSIVE up(par, d) AS (SELECT n.par, 0 UNION ALL SELECT x.par, d + 1 FROM up JOIN n x ON x.id = up.par) SELECT max(d) FROM up);
SELECT id, tags FROM n;
