-- A SELECT whose result or ORDER BY calls embed() computes the texts of
-- up to 64 rows at a time (EmbedRows): results must equal one-text
-- embed() everywhere: streaming rows past a batch boundary, LIMIT and
-- OFFSET, ORDER BY (buffered rows), a join (copied rows), INSERT ...
-- SELECT, NULL texts and two models.
CREATE TABLE t (id INTEGER PRIMARY KEY, body TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 150)
INSERT INTO t SELECT i, CASE WHEN i % 37 = 0 THEN NULL ELSE 'note number ' || (i % 70) || ' about item ' || i END FROM n;
CREATE TABLE f (id INTEGER PRIMARY KEY, v VECTOR(384), p VECTOR(256));
INSERT INTO f SELECT id, embed(body), embed(body, 'potion') FROM t;
SELECT count(*), count(v), count(p) FROM f;
SELECT count(*), sum(vec_distance_l2(f.v, embed(t.body)) = 0), sum(vec_distance_l2(f.p, embed(t.body, 'potion')) = 0) FROM t JOIN f ON f.id = t.id;
SELECT id, vec_dims(embed(body)) FROM t WHERE id % 10 = 3 LIMIT 5 OFFSET 2;
SELECT id FROM t ORDER BY vec_distance_cosine(embed(body), embed('note number 5 about item 75')), id LIMIT 3;
SELECT t.id, vec_distance_l2(embed(t.body), f.v) BETWEEN 0.3 AND 0.7 FROM t JOIN f ON f.id = t.id + 1 WHERE t.id BETWEEN 60 AND 70 ORDER BY t.id;
SELECT id, vec_distance_cosine(embed(body), embed('note')) BETWEEN 0.5 AND 0.7 FROM t WHERE id > 140;
