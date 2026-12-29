-- LIMIT near INT64_MAX with OFFSET: the top-k paths add them (fuzzer find:
-- signed overflow in select_buffered); results equal to sqlite3.
CREATE TABLE t (id INTEGER PRIMARY KEY, x INTEGER, e VECTOR(2));
INSERT INTO t VALUES (1, 5, '[1,0]'), (2, 3, '[0,1]'), (3, 9, '[1,1]'), (4, 1, '[2,1]'), (5, 7, '[1,2]');
SELECT id FROM t ORDER BY x LIMIT 9223372036854775807 OFFSET 3;
SELECT id FROM t ORDER BY vec_distance_l2(e, '[0,0]') LIMIT 9223372036854775807 OFFSET 2;
SELECT id FROM t ORDER BY x DESC LIMIT 9223372036854775807 OFFSET 9223372036854775807;
CREATE VIRTUAL TABLE f USING fts5(body);
INSERT INTO f (rowid, body) VALUES (1, 'a b'), (2, 'a'), (3, 'b a a');
SELECT rowid FROM f WHERE f MATCH 'a' ORDER BY rank LIMIT 9223372036854775807 OFFSET 1;
CREATE TABLE a(id INTEGER PRIMARY KEY, doc INT, v VECTOR(2));
INSERT INTO a VALUES (1, 1, '[1,0]'), (2, 1, '[0,1]'), (3, 2, '[1,1]'), (4, 2, '[2,1]'), (5, 3, '[1,3]');
SELECT a.id, b.id FROM a, a AS b WHERE a.id = 1 AND b.id <> 1 ORDER BY vec_distance_l2(a.v, b.v), b.id LIMIT 9223372036854775807 OFFSET 2;
SELECT b.doc FROM a, a AS b WHERE a.id = 1 AND b.doc <> 1 GROUP BY b.doc ORDER BY min(vec_distance_l2(a.v, b.v)) LIMIT 9223372036854775807 OFFSET 1;
SELECT doc, count(*) FROM a GROUP BY doc ORDER BY min(vec_distance_l2(v, '[1,0]')) LIMIT 9223372036854775807 OFFSET 1;
SELECT id FROM a ORDER BY vec_distance_l2(v, '[1,0]') + doc * 0.1 LIMIT 9223372036854775807 OFFSET 3;
SELECT id FROM (SELECT id, row_number() OVER (PARTITION BY doc ORDER BY vec_distance_l2(v, '[1,0]')) AS rn FROM a) WHERE rn = 1 ORDER BY id LIMIT 9223372036854775807 OFFSET 1;
