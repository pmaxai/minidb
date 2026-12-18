-- A constant text argument of a vector function is parsed once per
-- statement (cached on the argument), not once per row. Same results as
-- vector('…'); errors and NULLs as before.
CREATE TABLE d (id INTEGER PRIMARY KEY, e VECTOR(3));
INSERT INTO d VALUES (1, '[1,0,0]'), (2, '[0,1,0]'), (3, '[1,1,0]'), (4, '[0,0,1]'), (5, NULL);
SELECT id FROM d ORDER BY vec_distance_cosine(e, '[1,0.5,0]'), id LIMIT 3;
SELECT id, round(vec_distance_l2(e, '[0,0,1]'), 6) FROM d ORDER BY id;
SELECT id FROM d WHERE vec_distance_cosine('[0,1,0]', e) < 0.5 ORDER BY id;
SELECT id, vec_dims('[1,2,3,4]'), vec_to_json('[1, 2]') FROM d WHERE id < 3 ORDER BY id;
SELECT (SELECT count(*) FROM d AS x WHERE vec_distance_l2(x.e, '[1,0,0]') <= vec_distance_l2(o.e, '[1,0,0]')) FROM d AS o ORDER BY o.id;
SELECT id FROM d ORDER BY vec_distance_cosine(e, '[1,0]') LIMIT 1;
SELECT id FROM d ORDER BY vec_distance_cosine(e, '[1,0,') LIMIT 1;
SELECT id FROM d ORDER BY vec_distance_cosine(e, '[1,' || '0,0]'), id LIMIT 2;
