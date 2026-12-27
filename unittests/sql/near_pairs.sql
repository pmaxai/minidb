-- The nearest pairs of two tables' vectors (vecnear.c: what the best pairs so
-- far say of how near the others have to be), vectors under a distance and the
-- nearest one in correlated subqueries, many times in a statement (clusters),
-- vectors without a direction or missing. max(d, d) is the same distance in a
-- form that nothing recognises: both have to agree.
CREATE TABLE p (id INTEGER PRIMARY KEY, g INT, v VECTOR(4));
INSERT INTO p WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 2600) SELECT i, i % 7, '[' || (i * 7919 % 101 - 50) || ',' || (i * 104729 % 97 - 48) || ',' || (i * 31 % 89 - 44) || ',' || (i * 13 % 7 - 3) || ']' FROM c;
SELECT a.id, b.id, round(vec_distance_cosine(a.v, b.v), 9) FROM p a JOIN p b ON a.id < b.id WHERE a.id <= 200 ORDER BY vec_distance_cosine(a.v, b.v), a.id, b.id LIMIT 5;
SELECT a.id, b.id, round(vec_distance_cosine(a.v, b.v), 9) FROM p a JOIN p b ON a.id < b.id WHERE a.id <= 200 ORDER BY max(vec_distance_cosine(a.v, b.v), vec_distance_cosine(a.v, b.v)), a.id, b.id LIMIT 5;
SELECT a.id, b.id FROM p a JOIN p b ON a.id < b.id AND b.g <> a.g WHERE a.id <= 60 ORDER BY 1 - vec_distance_cosine(b.v, a.v) DESC, a.id, b.id LIMIT 4 OFFSET 2;
SELECT a.id, b.id FROM p a JOIN p b ON a.id < b.id AND b.g <> a.g WHERE a.id <= 60 ORDER BY max(vec_distance_cosine(a.v, b.v), vec_distance_cosine(a.v, b.v)), a.id, b.id LIMIT 4 OFFSET 2;
SELECT a.id, b.id FROM p a, p b WHERE a.id <= 60 AND a.id <> b.id ORDER BY vec_distance_l2(a.v, b.v), a.id, b.id LIMIT 4;
SELECT a.id, b.id FROM p a, p b WHERE a.id <= 60 AND a.id <> b.id ORDER BY max(vec_distance_l2(a.v, b.v), vec_distance_l2(a.v, b.v)), a.id, b.id LIMIT 4;
SELECT count(*), sum(a.id) FROM p a WHERE a.id <= 300 AND EXISTS (SELECT 1 FROM p b WHERE b.id < a.id + 1100 AND b.id <> a.id AND vec_distance_cosine(a.v, b.v) < 0.001);
SELECT count(*), sum(a.id) FROM p a WHERE a.id <= 300 AND EXISTS (SELECT 1 FROM p b WHERE b.id < a.id + 1100 AND b.id <> a.id AND max(vec_distance_cosine(a.v, b.v), vec_distance_cosine(a.v, b.v)) < 0.001);
SELECT sum((SELECT b.id FROM p b WHERE b.id <> a.id ORDER BY vec_distance_cosine(a.v, b.v), b.id LIMIT 1) * a.id) FROM p a WHERE a.id <= 100;
SELECT sum((SELECT b.id FROM p b WHERE b.id <> a.id ORDER BY max(vec_distance_cosine(a.v, b.v), vec_distance_cosine(a.v, b.v)), b.id LIMIT 1) * a.id) FROM p a WHERE a.id <= 100;
INSERT INTO p VALUES (3000, 1, '[0,0,0,0]'), (3001, 2, NULL);
SELECT a.id, b.id, vec_distance_cosine(a.v, b.v) FROM p a JOIN p b ON a.id < b.id WHERE a.id = 5 OR a.id = 9 ORDER BY vec_distance_cosine(a.v, b.v), a.id, b.id LIMIT 6;
SELECT a.id, b.id FROM p a JOIN p b ON a.id < b.id WHERE a.id < 50 ORDER BY vec_distance_cosine(a.v, b.v) NULLS LAST, a.id, b.id LIMIT 3;
SELECT a.id, b.id FROM p a LEFT JOIN p b ON a.id = b.id + 2599 ORDER BY vec_distance_cosine(a.v, b.v) NULLS LAST, a.id LIMIT 2;
-- the nearest one by a group: a search per row, too
SELECT sum(b * id), round(sum(d), 6) FROM (SELECT a.id, b.id AS b, min(vec_distance_cosine(a.v, b.v)) AS d FROM p a JOIN p b ON b.id <> a.id WHERE a.id < 60 GROUP BY a.id);
SELECT sum(b * id), round(sum(d), 6) FROM (SELECT a.id, b.id AS b, min(max(vec_distance_cosine(a.v, b.v), vec_distance_cosine(a.v, b.v))) AS d FROM p a JOIN p b ON b.id <> a.id WHERE a.id < 60 GROUP BY a.id);
SELECT count(*), round(sum(m), 6) FROM (SELECT max(1 - vec_distance_cosine(a.v, b.v)) AS m FROM p a JOIN p b ON b.g = a.g AND b.id <> a.id WHERE a.id < 60 GROUP BY a.id);
SELECT count(*), sum(n) FROM (SELECT count(*) AS n FROM p a JOIN p b ON b.g = a.g WHERE a.id < 20 GROUP BY a.id);
-- … among the rows of the same group, which an index finds
CREATE INDEX p_g ON p (g);
INSERT INTO p VALUES (3002, NULL, '[1,2,3,4]'), (3003, 99, '[1,2,3,4]');
SELECT sum(b * id), round(sum(d), 6) FROM (SELECT a.id, b.id AS b, min(vec_distance_cosine(a.v, b.v)) AS d FROM p a JOIN p b ON b.g = a.g AND b.id <> a.id WHERE a.id > 2550 AND b.id < 3000 GROUP BY a.id);
SELECT sum(b * id), round(sum(d), 6) FROM (SELECT a.id, b.id AS b, min(max(vec_distance_cosine(a.v, b.v), vec_distance_cosine(a.v, b.v))) AS d FROM p a JOIN p b ON b.g = a.g AND b.id <> a.id WHERE a.id > 2550 AND b.id < 3000 GROUP BY a.id);
SELECT count(*), sum(x * y), sum(k) FROM (SELECT a.id AS x, b.id AS y, row_number() OVER (PARTITION BY a.id ORDER BY vec_distance_l2(b.v, a.v), b.id) AS k FROM p a JOIN p b ON a.g = b.g AND b.id <> a.id WHERE a.id > 2550) WHERE k <= 3;
SELECT count(*), sum(x * y), sum(k) FROM (SELECT a.id AS x, b.id AS y, row_number() OVER (PARTITION BY a.id ORDER BY max(vec_distance_l2(b.v, a.v), vec_distance_l2(b.v, a.v)), b.id) AS k FROM p a JOIN p b ON a.g = b.g AND b.id <> a.id WHERE a.id > 2550) WHERE k <= 3;
SELECT count(*), sum(a.id * b.id) FROM p a JOIN p b ON a.g = b.g AND a.id < b.id WHERE vec_distance_cosine(a.v, b.v) < 0.01;
SELECT count(*), sum(a.id * b.id) FROM p a JOIN p b ON a.g = b.g AND a.id < b.id WHERE max(vec_distance_cosine(a.v, b.v), vec_distance_cosine(a.v, b.v)) < 0.01;
SELECT count(*), sum(a.id) FROM p a WHERE EXISTS (SELECT 1 FROM p b WHERE b.g = a.g AND b.id < a.id AND vec_distance_cosine(a.v, b.v) < 0.003);
SELECT count(*), sum(a.id) FROM p a WHERE EXISTS (SELECT 1 FROM p b WHERE b.g = a.g AND b.id < a.id AND max(vec_distance_cosine(a.v, b.v), vec_distance_cosine(a.v, b.v)) < 0.003);
SELECT sum((SELECT count(*) FROM p b WHERE b.g = a.g AND vec_distance_l2(a.v, b.v) <= 20) * a.id) FROM p a;
SELECT sum((SELECT count(*) FROM p b WHERE b.g = a.g AND max(vec_distance_l2(a.v, b.v), vec_distance_l2(a.v, b.v)) <= 20) * a.id) FROM p a;
SELECT a.id, b.id FROM p a JOIN p b ON a.g = b.g AND a.id < b.id ORDER BY vec_distance_cosine(a.v, b.v) NULLS LAST, a.id, b.id LIMIT 4;
SELECT a.id, b.id FROM p a JOIN p b ON a.g = b.g AND a.id < b.id ORDER BY max(vec_distance_cosine(a.v, b.v), vec_distance_cosine(a.v, b.v)) NULLS LAST, a.id, b.id LIMIT 4;
