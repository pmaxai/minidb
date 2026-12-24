-- vector searches in joins, windows and subqueries (sqlite3 with the distances written in Python gives the same rows)
CREATE TABLE c(id INTEGER PRIMARY KEY, doc INT, lang TEXT, v VECTOR(3));
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 3000)
INSERT INTO c SELECT i, i % 100, CASE i % 4 WHEN 0 THEN 'fr' WHEN 1 THEN 'de' ELSE 'en' END, CASE WHEN i % 50 = 7 THEN NULL ELSE '[' || (i % 17 - 8) || ',' || ((i * 7) % 23 - 11) || ',' || ((i * i) % 19 + 1) || ']' END FROM n;
CREATE TABLE qs(id INTEGER PRIMARY KEY, v VECTOR(3));
INSERT INTO qs(v) VALUES ('[1,2,3]'), ('[-3,0.5,9]'), ('[4,-4.5,3]');
-- the nearest for each row of another table
SELECT q, id, rn FROM (SELECT qs.id AS q, c.id, row_number() OVER (PARTITION BY qs.id ORDER BY vec_distance_cosine(c.v, qs.v), c.id) AS rn FROM qs, c WHERE c.v IS NOT NULL) WHERE rn <= 2 ORDER BY q, rn;
EXPLAIN SELECT q, id, rn FROM (SELECT qs.id AS q, c.id, row_number() OVER (PARTITION BY qs.id ORDER BY vec_distance_cosine(c.v, qs.v), c.id) AS rn FROM qs, c WHERE c.v IS NOT NULL) WHERE rn <= 2 ORDER BY q, rn;
SELECT a, b, rn FROM (SELECT a.id AS a, b.id AS b, rank() OVER (PARTITION BY a.id ORDER BY vec_distance_l2(a.v, b.v)) AS rn FROM c a JOIN c b ON b.id <> a.id WHERE a.id BETWEEN 5 AND 6 AND b.v IS NOT NULL AND b.lang = 'en') WHERE rn = 1 ORDER BY a, b;
SELECT a, lang, b, rn FROM (SELECT a.id AS a, b.lang, b.id AS b, row_number() OVER (PARTITION BY a.id, b.lang ORDER BY vec_distance_l2(a.v, b.v), b.id) AS rn FROM qs a, c b WHERE b.v IS NOT NULL) WHERE rn = 1 AND a = 2 ORDER BY a, lang;
SELECT q, id FROM (SELECT qs.id AS q, c.id, row_number() OVER (PARTITION BY qs.id ORDER BY vec_distance_cosine(c.v, qs.v), c.id) AS rn FROM qs, c WHERE c.doc = qs.id AND c.v IS NOT NULL) WHERE rn = 1 ORDER BY q;
-- rows without a vector come first
SELECT q, id FROM (SELECT qs.id AS q, c.id, row_number() OVER (PARTITION BY qs.id ORDER BY vec_distance_cosine(c.v, qs.v), c.id) AS rn FROM qs, c) WHERE rn <= 2 AND q = 1 ORDER BY q, rn;
-- those near a vector of another table, with conditions on either
SELECT qs.id, count(*), min(c.id) FROM c JOIN qs ON vec_distance_cosine(qs.v, c.v) < 0.02 WHERE c.v IS NOT NULL GROUP BY qs.id;
SELECT qs.id, count(*), min(c.id) FROM c JOIN qs ON vec_distance_cosine(qs.v, c.v) < 0.05 WHERE c.lang = 'fr' AND c.doc IN (4, 8, 12, 16) GROUP BY qs.id;
EXPLAIN SELECT count(*) FROM c JOIN qs ON vec_distance_cosine(qs.v, c.v) < 0.02 WHERE c.v IS NOT NULL AND c.lang = 'fr';
SELECT qs.id, count(*) FROM c JOIN qs ON vec_distance_l2(qs.v, c.v) < 100 WHERE c.doc = 3 GROUP BY qs.id;
-- conditions that take longer to test than a distance
SELECT id FROM c WHERE v IS NOT NULL AND (lang = 'fr' OR id % 3 = 0) ORDER BY vec_distance_cosine(v, '[1,2,3]'), id LIMIT 4;
SELECT id FROM c WHERE v IS NOT NULL AND (lang = 'fr' OR id % 3 = 0) AND length(lang) > 2 ORDER BY vec_distance_cosine(v, '[1,2,3]'), id LIMIT 4;
SELECT id FROM c WHERE (lang = 'fr' OR id % 3 = 0) ORDER BY vec_distance_cosine(v, '[1,2,3]'), id LIMIT 2;
SELECT qs.id, (SELECT c.id FROM c WHERE c.v IS NOT NULL AND (lang = 'fr' OR c.id % 3 = 0) ORDER BY vec_distance_cosine(c.v, qs.v), c.id LIMIT 1) FROM qs;
-- numbers on rounded distances and scores
SELECT id, r FROM (SELECT id, round(vec_distance_cosine(v, '[1,2,3]'), 4) AS r FROM c WHERE v IS NOT NULL AND doc IN (1, 2, 3)) WHERE r < 0.05 ORDER BY r, id;
SELECT count(*) FROM (SELECT id, round(1 - vec_distance_cosine(v, '[1,2,3]'), 2) AS score FROM c) WHERE score >= 0.98;
SELECT id, score FROM (SELECT id, round(1 - vec_distance_cosine(v, '[1,2,3]'), 2) AS score FROM c) WHERE score > 0.99 ORDER BY score DESC, id LIMIT 50;
SELECT count(*) FROM c WHERE vec_distance_l2(v, '[1,2,3]') < 9 AND vec_distance_l2(v, '[1,2,3]') <= 1.5;
SELECT id FROM c WHERE vec_distance_l2(v, '[1,2,3]') < 2.5 ORDER BY vec_distance_l2(v, '[4,2,3]'), id LIMIT 3;
