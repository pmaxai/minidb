-- vector_scan sq8: top-k scans of 16384+ rows read int8 copies with exact
-- bounds; answers must be the exact ones, also after rows change (a row
-- updated twice between queries must not look unchanged).
CREATE TABLE t (id INTEGER PRIMARY KEY, cat INTEGER, e VECTOR(4));
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 20000)
INSERT INTO t SELECT x, x % 10, vector(
  '[' || (((x * 7919) % 1000 - 500) / 100.0) || ',' || (((x * 104729) % 997 - 498) / 100.0) || ','
      || (((x * 31337) % 991 - 495) / 100.0) || ',' || (((x * 65537) % 983 - 491) / 100.0) || ']') FROM c;
SELECT count(*) FROM t;
SELECT id, round(vec_distance_cosine(e, '[1,0.5,0,-0.5]'), 9) AS d FROM t ORDER BY d, id LIMIT 4;
SELECT id FROM t ORDER BY vec_distance_cosine(e, '[1,0.5,0,-0.5]') DESC LIMIT 3;
SELECT id, round(vec_distance_l2(e, '[1,2,3,4]'), 9) AS d FROM t ORDER BY d LIMIT 3;
SELECT id FROM t WHERE cat < 9 ORDER BY vec_distance_l2(e, '[-4,0,4,0]') LIMIT 3;
SELECT id FROM t ORDER BY vec_distance_cosine(e, '[1,0.5,0,-0.5]') LIMIT 2 OFFSET 2;
UPDATE t SET e = '[-1,-1,-1,-1]' WHERE id = 500;
UPDATE t SET e = '[1,0.5,0,-0.5]' WHERE id = 500;
SELECT id, round(vec_distance_cosine(e, '[1,0.5,0,-0.5]'), 9) AS d FROM t ORDER BY d, id LIMIT 3;
DELETE FROM t WHERE id % 7 = 0;
INSERT INTO t VALUES (30000, 1, '[2,1,0,-1]');
SELECT id FROM t ORDER BY vec_distance_cosine(e, '[1,0.5,0,-0.5]') LIMIT 3;
UPDATE t SET e = NULL WHERE id = 3;
SELECT id FROM t ORDER BY vec_distance_cosine(e, '[1,0.5,0,-0.5]') LIMIT 2;
