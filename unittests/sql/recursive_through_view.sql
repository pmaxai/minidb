-- Recursive WITH tables whose steps read UNION ALL views, or views of a table of the WITH table's name
CREATE TABLE tree(id INTEGER PRIMARY KEY, parent INT, name TEXT, k INT);
INSERT INTO tree VALUES (1,NULL,'a',1),(2,1,'b',2),(3,1,'c',3),(4,2,'d',4),(5,4,'e',5);
CREATE VIEW v AS SELECT * FROM tree WHERE id < 3 UNION ALL SELECT * FROM tree WHERE id >= 3;
CREATE VIEW w AS SELECT * FROM tree;
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION SELECT t.id, c.d + 1 FROM v t JOIN c ON c.id = t.parent WHERE c.d < 3) SELECT c.d, x.* FROM v x JOIN c ON c.id = x.id WHERE (SELECT count(*) FROM c) > 1 ORDER BY x.id;
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION SELECT t.id, c.d + 1 FROM v t JOIN c ON c.id = t.parent WHERE c.d < 3) SELECT c.d, x.* FROM w x JOIN c ON c.id = x.id WHERE (SELECT count(*) FROM c) > 1 ORDER BY x.id;
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION SELECT t.id, c.d + 1 FROM tree t JOIN c ON c.id = t.parent WHERE c.d < 3) SELECT c.d, x.* FROM v x JOIN c ON c.id = x.id WHERE (SELECT count(*) FROM c) > 1 ORDER BY x.id;
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION SELECT t.id, c.d + 1 FROM tree t JOIN c ON c.id = t.parent WHERE c.d < 3) SELECT x.* FROM v x WHERE x.id IN (SELECT id FROM c) ORDER BY x.id;
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION ALL SELECT t.id, c.d + 1 FROM w t JOIN c ON c.id = t.parent WHERE c.d < 3) SELECT x.* FROM v x WHERE x.id IN (SELECT id FROM c) ORDER BY x.id;
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION ALL SELECT t.id, c.d + 1 FROM w t JOIN c ON c.id = t.parent WHERE c.d < 3) SELECT x.id FROM (SELECT * FROM tree WHERE id < 3 UNION ALL SELECT * FROM tree WHERE id >= 3) x WHERE x.id IN (SELECT id FROM c) ORDER BY x.id;
WITH RECURSIVE c(id, d) AS (SELECT 1, 0 UNION ALL SELECT t.id, c.d + 1 FROM (SELECT * FROM tree WHERE id < 3 UNION ALL SELECT * FROM tree WHERE id >= 3) t JOIN c ON c.id = t.parent WHERE c.d < 3) SELECT x.id FROM tree x WHERE x.id IN (SELECT id FROM c) ORDER BY x.id;
WITH RECURSIVE tree(id, d) AS (SELECT 1, 0 UNION ALL SELECT t.id, d + 1 FROM tree JOIN w t ON t.parent = tree.id) SELECT x.id FROM w x WHERE x.id IN (SELECT id FROM tree) ORDER BY x.id;
WITH RECURSIVE tree(id, d) AS (SELECT 1, 0 UNION ALL SELECT t.id, d + 1 FROM tree JOIN w t ON t.parent = tree.id) SELECT id, d FROM tree ORDER BY id;
WITH RECURSIVE tree(id, d) AS (SELECT id, 0 FROM w WHERE id = 2 UNION ALL SELECT t.id, d + 1 FROM tree JOIN w t ON t.parent = tree.id) SELECT x.id, (SELECT d FROM tree WHERE tree.id = x.id) FROM w x ORDER BY x.id;
WITH tree(id, d) AS (SELECT id, 0 FROM w WHERE id = 2 UNION ALL SELECT id, 1 FROM v WHERE id = 3) SELECT x.id, (SELECT d FROM tree WHERE tree.id = x.id) FROM w x ORDER BY x.id;
DELETE FROM tree WHERE id IN (WITH RECURSIVE c(id, d) AS (SELECT 2, 0 UNION ALL SELECT t.id, d + 1 FROM c JOIN v t ON t.parent = c.id) SELECT id FROM c WHERE d > 0);
SELECT * FROM tree ORDER BY id;
