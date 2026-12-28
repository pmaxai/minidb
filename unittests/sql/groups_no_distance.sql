-- GROUP BY … ORDER BY min(distance) LIMIT where some rows, and all of some
-- groups', have no vector: these groups come first, also if more rows are
-- without one than a search for the nearest takes, and for a score of the
-- distance.
CREATE TABLE docs (id INTEGER PRIMARY KEY, title TEXT);
INSERT INTO docs WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 700) SELECT i, 't' || i FROM n;
CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc INT, e VECTOR(2));
INSERT INTO chunks WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 2100) SELECT i, i % 700 + 1, CASE WHEN i % 45 = 0 OR i % 700 IN (12, 333) THEN NULL ELSE '[' || (i * 37 % 101 / 50.0) || ',' || (i * 53 % 97 / 40.0) || ']' END FROM n;
SELECT count(*), count(e) FROM chunks;
SELECT m.doc, min(round(vec_distance_l2(m.e, '[1,1]'), 1)) AS k FROM chunks m JOIN docs d ON d.id = m.doc GROUP BY m.doc ORDER BY k, m.doc LIMIT 6;
SELECT m.doc, min(round(vec_distance_l2(m.e, '[1,1]'), 1)) AS k FROM chunks m GROUP BY m.doc ORDER BY k, m.doc LIMIT 6;
SELECT m.doc, round(min(vec_distance_l2(m.e, '[1,1]')), 3) AS k FROM chunks m JOIN docs d ON d.id = m.doc GROUP BY m.doc ORDER BY min(vec_distance_l2(m.e, '[1,1]')) LIMIT 6;
SELECT m.doc, max(1 - round(vec_distance_l2(m.e, '[1,1]'), 1)) AS k FROM chunks m JOIN docs d ON d.id = m.doc GROUP BY m.doc ORDER BY k DESC, m.doc LIMIT 4;
SELECT m.doc, max(1 - round(vec_distance_l2(m.e, '[1,1]'), 1)) AS k FROM chunks m JOIN docs d ON d.id = m.doc GROUP BY m.doc ORDER BY k DESC NULLS FIRST, m.doc LIMIT 4;
UPDATE chunks SET e = '[3,3]' WHERE doc IN (13, 334) AND id > 700;
SELECT m.doc, min(round(vec_distance_l2(m.e, '[1,1]'), 1)) AS k FROM chunks m JOIN docs d ON d.id = m.doc GROUP BY m.doc ORDER BY k, m.doc LIMIT 6;
