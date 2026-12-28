-- The nearest rows of a joined view, in a process that has read nothing yet:
-- the conditions on the view's other table, by which the search in the file
-- goes, named their columns by places in the join (a crash).
CREATE TABLE docs (id INTEGER PRIMARY KEY, title TEXT, tenant INT);
CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc INT, v VECTOR(4));
INSERT INTO docs WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 600) SELECT i, 'doc ' || i, i % 9 FROM n;
INSERT INTO chunks WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 9000) SELECT i, i * 7 % 600 + 1, '[' || (i % 13 - 6) || ',' || (i % 101 - 50) || ',' || (i % 7) || ',' || (i % 1009 - 500) || ']' FROM n;
CREATE VECTOR INDEX cv ON chunks (v) METRIC cosine;
CREATE VIEW both AS SELECT c.id, c.v AS vec, d.title, d.tenant FROM chunks c JOIN docs d ON d.id = c.doc;
-- process
SELECT id, title FROM both WHERE tenant = 3 ORDER BY vec_distance_cosine(vec, '[1,20,3,40]'), id LIMIT 3;
-- process
SELECT id, title FROM (SELECT d.title, c.id, c.v AS w, d.tenant AS t FROM docs d JOIN chunks c ON d.id = c.doc) WHERE t = 5 AND title <> 'doc 5' ORDER BY vec_distance_cosine(w, '[1,20,3,40]'), id LIMIT 3;
-- process
WITH s AS (SELECT id, doc, vec_distance_cosine(v, '[1,20,3,40]') AS d FROM chunks), r AS (SELECT *, row_number() OVER (PARTITION BY doc ORDER BY d, id) AS rn FROM s) SELECT r.id, docs.title FROM r JOIN docs ON docs.id = r.doc WHERE rn = 1 AND docs.tenant < 7 ORDER BY r.d, r.id LIMIT 4;
-- process
WITH s AS (SELECT id, doc, vec_distance_cosine(v, '[1,20,3,40]') AS d FROM chunks), r AS (SELECT *, row_number() OVER (PARTITION BY doc ORDER BY d, id) AS rn FROM s) SELECT r.id, docs.title FROM r JOIN docs ON docs.id = r.doc WHERE rn = 1 AND docs.id = 77 ORDER BY r.d, r.id LIMIT 4;
SELECT id, doc FROM (SELECT id, doc, row_number() OVER (PARTITION BY doc ORDER BY vec_distance_cosine(v, '[1,20,3,40]'), id) AS rn, vec_distance_cosine(v, '[1,20,3,40]') AS d FROM chunks) WHERE rn = 1 ORDER BY d, id LIMIT 4;
