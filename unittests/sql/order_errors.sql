-- The best rows by a column, WHERE tested on these alone: not if it is an
-- error for a row that none would look at.
CREATE TABLE t(id INTEGER PRIMARY KEY, b REAL, m TEXT, v, w VECTOR(3));
INSERT INTO t WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i < 9000) SELECT i, (i*7919%9973)/7.0, json_object('lang', CASE i%3 WHEN 0 THEN 'en' ELSE 'de' END, 'year', 2000+i%25), '[' || (i%7) || ',1,' || (i%5) || ']', '[' || (i%7) || ',1,' || (i%5) || ']' FROM n;
SELECT id FROM t WHERE json_extract(m, '$.lang') = 'en' ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE json_extract(m, '$.lang') = 'en' ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE m->>'$.year' > 2010 AND id > 100 ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE m->>'$.year' > 2010 AND id > 100 ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE vec_distance_l2(v, '[1,1,1]') < 2 ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE vec_distance_l2(w, '[1,1,1]') < 2 ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE abs(id - 500) > 3 ORDER BY b DESC LIMIT 3;
UPDATE t SET m = '{"lang":', v = '[1,2]' WHERE b = 0 OR id = 9973 % 9000;
SELECT id FROM t WHERE json_extract(m, '$.lang') = 'en' ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE m->>'$.year' > 2010 AND id > 100 ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE vec_distance_l2(v, '[1,1,1]') < 2 ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE vec_distance_l2(w, '[1,1,1]') < 2 ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE vec_distance_l2(w, '[1,1]') < 2 ORDER BY b DESC LIMIT 3;
SELECT id FROM t WHERE m->>'$.year' > 2010 AND id > 100 ORDER BY b DESC LIMIT 3;
