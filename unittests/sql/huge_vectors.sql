-- Numbers whose squares overflow a float: the index has no place for such
-- vectors (its clusters' centres became NaN: a crash, then wrong rows).
CREATE TABLE t(id INTEGER PRIMARY KEY, e VECTOR(4));
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 9000)
INSERT INTO t SELECT x, vector('[' || CASE WHEN x % 1000 = 7 THEN '3e38' ELSE (x * 7919 % 1000) / 100.0 END || ',' || ((x * 104729 % 997) / 100.0) || ',' ||
    ((x * 1299709 % 991) / 100.0) || ',' || CASE WHEN x % 3000 = 8 THEN '-1e30' ELSE (x * 611953 % 983) / 100.0 END || ']') FROM c;
SELECT id, round(vec_distance_l2(e, vector('[5,5,5,5]')), 4) AS d FROM t ORDER BY d, id LIMIT 4;
CREATE VECTOR INDEX te ON t(e) METRIC l2;
SELECT id, round(vec_distance_l2(e, vector('[5,5,5,5]')), 4) FROM t ORDER BY vec_distance_l2(e, vector('[5,5,5,5]')) LIMIT 4;
SELECT id FROM t ORDER BY vec_distance_l2(e, vector('[3e38,5,5,5]')) LIMIT 9;
SELECT id FROM t WHERE id > 100 ORDER BY vec_distance_l2(e, vector('[5,5,5,-1e30]')) LIMIT 2;
-- without them the index is used again
DELETE FROM t WHERE id % 1000 = 7 OR id % 3000 = 8;
SELECT id, round(vec_distance_l2(e, vector('[5,5,5,5]')), 4) FROM t ORDER BY vec_distance_l2(e, vector('[5,5,5,5]')) LIMIT 4;
SELECT count(*) FROM (SELECT id FROM t ORDER BY vec_distance_l2(e, vector('[2e25,5,5,5]')) LIMIT 5);
CREATE VECTOR INDEX tc ON t(e) METRIC cosine;
INSERT INTO t VALUES (9001, vector('[3e38,3e38,3e38,3e38]')), (9002, vector('[1e-30,1e-30,1e-30,1e-30]'));
SELECT id FROM t WHERE id > 8000 ORDER BY vec_distance_cosine(e, vector('[5,5,5,5]')), id LIMIT 2;
-- sums of squares that 32-bit floats have no room for (32 dimensions and more)
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 40)
SELECT round(vec_distance_l2(vector('[' || group_concat('1e20') || ']'), vector('[' || group_concat('0') || ']')) / 1e20, 4) AS far,
       round(vec_distance_l2(vector('[' || group_concat('1e-25') || ']'), vector('[' || group_concat('0') || ']')) * 1e25, 4) AS near,
       round(vec_distance_cosine(vector('[' || group_concat('1e-25') || ']'), vector('[' || group_concat(x % 2) || ']')), 6) AS small,
       round(vec_distance_cosine(vector('[' || group_concat('1e25') || ']'), vector('[' || group_concat(x % 2) || ']')), 6) AS large FROM c;
