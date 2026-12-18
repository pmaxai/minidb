-- Calls with constant arguments are computed once per statement and the
-- result reused for every row; calls that read a column (own or outer
-- query) must still be computed per row.
CREATE TABLE t (x INTEGER, v VECTOR(2));
INSERT INTO t VALUES (-1, '[1, 0]'), (2, '[0, 1]'), (-3, '[1, 1]');
SELECT x, abs(x), abs(-5), upper(lower('Ab')) || x FROM t ORDER BY x;
SELECT x, (SELECT abs(t.x) + abs(-1)) FROM t ORDER BY x;
SELECT x, round(vec_distance_l2(v, vector('[1, 0]')), 4) FROM t ORDER BY vec_distance_l2(v, vector('[1, 0]')), x;
SELECT x FROM t ORDER BY vec_distance_cosine(v, vector('[0, 2]')) LIMIT 1;
SELECT x, vec_distance_l2(v, vector('[1, 0, 0]')) FROM t;
SELECT count(*), abs(-2) FROM t WHERE x > abs(-2) - 4;
