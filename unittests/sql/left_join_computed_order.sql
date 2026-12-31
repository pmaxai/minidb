-- The rows of a LEFT JOIN with a view that computes the column compared: no automatic index, as in SQLite
CREATE TABLE tree(id TEXT, up NUMERIC, name TEXT);
INSERT INTO tree VALUES (1,NULL,'É'),(2,NULL,'É'),(3,1,'A'),(4,3,'b'),(5,4,'é'),(6,1,'b'),(7,2,'É'),(8,7,'c'),(9,1,'A'),(10,2,'c'),(11,2,'A'),(12,4,'C ');
CREATE VIEW v_tree AS SELECT id, +up AS up, name FROM tree;
CREATE TABLE s(k);
INSERT INTO s VALUES (2),(4),(1);
SELECT s.k, t.id FROM s LEFT JOIN v_tree t ON t.up = s.k;
SELECT s.k, t.id FROM s JOIN v_tree t ON t.up = s.k;
SELECT s.k, t.id FROM s LEFT JOIN tree t ON +t.up = s.k;
SELECT s.k, t.id FROM s LEFT JOIN tree t ON t.up = s.k;
SELECT s.k, t.id FROM (VALUES (2), (4), (1)) x JOIN s ON s.k = x.column1 LEFT JOIN v_tree t ON t.up = s.k;
WITH s(k) AS (VALUES (2), (4), (1)) SELECT s.k, t.id FROM s LEFT JOIN v_tree t ON t.up = s.k;
WITH RECURSIVE s(k) AS (VALUES (2), (4), (1) UNION ALL SELECT id FROM s LEFT JOIN v_tree t ON t.up = s.k WHERE s.k < 5) SELECT k FROM s;
WITH RECURSIVE s(k) AS (VALUES (2), (4), (1) UNION ALL SELECT id FROM s LEFT JOIN tree t ON +t.up = s.k WHERE s.k < 5) SELECT k FROM s;
WITH RECURSIVE s(k) AS (VALUES (2), (4), (1) UNION ALL SELECT id FROM s JOIN tree t ON +t.up = s.k WHERE s.k < 5) SELECT k FROM s;
WITH RECURSIVE s(k) AS (VALUES (2), (4), (1) UNION ALL SELECT id FROM s JOIN tree t ON t.up = s.k WHERE s.k < 5) SELECT k FROM s;
