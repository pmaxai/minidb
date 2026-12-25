-- A query of zeros has a cosine distance to no row; some rows have none to any query.
CREATE TABLE v(id INTEGER PRIMARY KEY, k INT, e VECTOR(2));
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 17000) INSERT INTO v SELECT i, i % 5, CASE WHEN i % 100 = 7 THEN NULL WHEN i % 100 = 9 THEN vector('[0,0]') ELSE vector('[' || (i % 37 - 18) || ',' || (i % 41 - 20.5) || ']') END FROM s;
SELECT id FROM v ORDER BY vec_distance_cosine(e, vector('[1,2]')), id LIMIT 3;
SELECT id FROM v ORDER BY vec_distance_cosine(e, vector('[1,2]')) DESC, id LIMIT 3;
SELECT id FROM v ORDER BY vec_distance_cosine(e, vector('[0,0]')), id LIMIT 3;
SELECT id FROM v ORDER BY vec_distance_cosine(e, vector('[0,0]')), id DESC LIMIT 3;
SELECT id FROM v ORDER BY vec_distance_cosine(e, vector('[0,0]')) DESC, id LIMIT 3;
SELECT id FROM v WHERE id > 16000 ORDER BY vec_distance_cosine(e, vector('[0,0]')), id LIMIT 3;
SELECT id FROM v WHERE id > 16000 AND e IS NOT NULL ORDER BY vec_distance_cosine(e, vector('[0,0]')), id LIMIT 7 OFFSET 4;
SELECT id FROM v WHERE k = 2 ORDER BY vec_distance_cosine(e, vector('[0,0]')), id DESC LIMIT 3;
SELECT id FROM v WHERE k = 2 ORDER BY vec_distance_l2(e, vector('[0,0]')), id DESC LIMIT 3;
SELECT a.id, (SELECT m.id FROM v m WHERE m.id > a.id ORDER BY vec_distance_cosine(m.e, a.e), m.id LIMIT 1) FROM v a WHERE a.id IN (5, 7, 8, 9, 10);
CREATE VECTOR INDEX vi ON v (e) METRIC cosine;
SELECT id FROM v ORDER BY vec_distance_cosine(e, vector('[0,0]')), id LIMIT 3;
SELECT id FROM v WHERE e IS NOT NULL ORDER BY vec_distance_cosine(e, vector('[0,0]')) DESC, id LIMIT 3;
SELECT id FROM v WHERE id > 9000 ORDER BY vec_distance_cosine(e, vector('[0,0]')), id LIMIT 3 OFFSET 16;
