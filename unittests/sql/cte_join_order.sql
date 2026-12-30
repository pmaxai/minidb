-- the order of rows of joins with WITH tables: how many rows SQLite expects of them
CREATE TABLE tree(id INTEGER PRIMARY KEY, parent INT, name TEXT, k INT);
INSERT INTO tree VALUES (1,NULL,'a',1),(2,1,'b',1),(3,1,'c',2),(4,2,'d',2),(5,2,'e',3),(6,3,'f',1),(7,1,'g',2),(8,7,'h',3);
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION ALL SELECT tree.id, c.d + 1 FROM tree JOIN c ON tree.parent = c.id) SELECT c.id, tree.name, d FROM c JOIN tree ON tree.id = c.id;
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION ALL SELECT tree.id, c.d + 1 FROM tree JOIN c ON tree.parent = c.id LIMIT 5) SELECT c.id, tree.name, d FROM c JOIN tree ON tree.id = c.id;
WITH RECURSIVE c(id, d) AS (SELECT 8, 0 UNION ALL SELECT tree.parent, c.d + 1 FROM tree JOIN c ON tree.id = c.id WHERE tree.parent IS NOT NULL) SELECT c.id, tree.name, d FROM c JOIN tree ON tree.id = c.id;
CREATE INDEX i0 ON tree(parent);
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION SELECT t.id, c.d + 1 FROM c JOIN tree t ON t.parent = c.id WHERE c.d < 3) SELECT c.d, x.* FROM tree x JOIN c ON c.id = x.id;
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION ALL SELECT t.id, c.d + 1 FROM c JOIN tree t ON t.parent = c.id) SELECT x.*, c.* FROM c x JOIN c ON x.id = c.id + 1;
WITH c(id, d) AS (SELECT id, k FROM tree ORDER BY id DESC LIMIT 7) SELECT x.*, c.* FROM c JOIN c x ON x.d = c.d;
WITH c(id, d) AS (SELECT id, k FROM tree ORDER BY id DESC LIMIT 7) SELECT * FROM (SELECT count(*) AS n FROM c) y JOIN c ON y.n > c.d JOIN tree t ON t.k = c.d;
WITH c(id, d) AS (SELECT id, k FROM tree ORDER BY id DESC LIMIT 7) SELECT c.id, t.id FROM tree t JOIN c ON t.k = c.d WHERE (SELECT count(*) FROM c) > 2;
-- ranges, BETWEEN and IS over columns that are equal
CREATE INDEX i1 ON tree(k, parent);
CREATE TABLE one(n INT);
INSERT INTO one VALUES (3), (2);
CREATE TABLE c(id INT, d INT);
INSERT INTO c SELECT id, k FROM tree ORDER BY id DESC LIMIT 7;
SELECT y.n, c.d, x.id FROM one y JOIN c ON y.n > c.d JOIN tree x ON x.k = c.d;
SELECT y.n, c.d, x.id FROM one y JOIN c ON c.d BETWEEN y.n AND 9 JOIN tree x ON x.k = c.d;
SELECT y.n, c.id, x.id FROM one y JOIN c ON c.d IS y.n JOIN tree x ON x.k = c.d;
SELECT a.id, b.id FROM tree a JOIN tree b ON (b.id = a.parent OR b.id = 2);
SELECT a.id, b.id FROM one, tree a JOIN tree b WHERE b.id >= n AND b.k > n - 2 AND a.id = 1;
