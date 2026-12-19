-- Window functions row_number/rank/dense_rank OVER ([PARTITION BY] [ORDER BY])
-- (stage 8); results and row order checked against SQLite 3.53 (windows
-- done last to first, each a stable sort of the previous order).
-- Also over GROUP BY groups (aggregates in OVER). ntile() is not supported.
CREATE TABLE t (id INTEGER PRIMARY KEY, g TEXT, x INTEGER);
INSERT INTO t VALUES (1,'a',10),(2,'a',20),(3,'b',10),(4,'a',10),(5,'b',NULL),(6,'c',5),(7,'b',10);
SELECT id, row_number() OVER (ORDER BY x), rank() OVER (ORDER BY x), dense_rank() OVER (ORDER BY x) FROM t;
SELECT id, g, x, row_number() OVER (PARTITION BY g ORDER BY x DESC), rank() OVER (PARTITION BY g ORDER BY x) AS r FROM t ORDER BY g, r, id;
SELECT id, row_number() OVER () FROM t WHERE x >= 10;
SELECT id FROM t ORDER BY row_number() OVER (ORDER BY id DESC) LIMIT 3;
SELECT row_number() OVER ();
SELECT a.id, b.id, row_number() OVER (ORDER BY a.id DESC, b.id) FROM t a JOIN t b ON a.g = b.g AND a.id < b.id;
SELECT id, rank() OVER (ORDER BY x NULLS LAST) FROM t ORDER BY id;
SELECT * FROM (SELECT id, row_number() OVER (ORDER BY x DESC, id) AS r FROM t) WHERE r <= 3;
SELECT id FROM t WHERE row_number() OVER () > 1;
SELECT count(*), row_number() OVER () FROM t;
SELECT ntile(2) OVER () FROM t;
SELECT row_number(1) OVER () FROM t;
SELECT id, row_number() OVER (ORDER BY x) - 1 AS z FROM t ORDER BY z DESC LIMIT 2 OFFSET 1;
SELECT DISTINCT g, dense_rank() OVER (ORDER BY g) FROM t;
WITH kw AS (SELECT id, row_number() OVER (ORDER BY x) AS r FROM t) SELECT t.id, kw.r FROM t LEFT JOIN kw ON kw.id = t.id ORDER BY t.id;
SELECT id, row_number() OVER (ORDER BY x), row_number() OVER (ORDER BY id DESC) FROM t;
SELECT id, row_number() OVER (ORDER BY id DESC), row_number() OVER (ORDER BY x) FROM t;
SELECT id, row_number() OVER (PARTITION BY g), row_number() OVER (ORDER BY x DESC) FROM t;
SELECT id, rank() OVER (PARTITION BY g ORDER BY x), dense_rank() OVER (PARTITION BY g ORDER BY x) FROM t;
SELECT g, x, rank() OVER (ORDER BY g, x) FROM t ORDER BY 3 DESC, 1;
CREATE TABLE docs (id INTEGER PRIMARY KEY, body TEXT, e VECTOR(3));
INSERT INTO docs VALUES (1,'lost parcel','[1,0,0]'),(2,'found key','[0,1,0]'),(3,'parcel tracking','[0.9,0.1,0]'),(4,'weather','[0,0,1]'),(5,'lost key','[0.5,0.5,0]');
WITH kw AS (SELECT id, row_number() OVER (ORDER BY s) AS r FROM (SELECT id, -length(body) AS s FROM docs WHERE body LIKE '%parcel%' ORDER BY s LIMIT 50)),
     mv AS (SELECT id, row_number() OVER (ORDER BY d) AS r FROM (SELECT id, vec_distance_cosine(e, '[1,0,0]') AS d FROM docs ORDER BY d LIMIT 3))
SELECT docs.id, docs.body, coalesce(1.0 / (60 + kw.r), 0) + coalesce(1.0 / (60 + mv.r), 0) AS score
FROM docs LEFT JOIN kw ON kw.id = docs.id LEFT JOIN mv ON mv.id = docs.id
WHERE kw.id IS NOT NULL OR mv.id IS NOT NULL ORDER BY score DESC LIMIT 10;
SELECT id, (SELECT count(*) FROM docs d2 WHERE d2.id <= docs.id), rank() OVER (ORDER BY (SELECT max(id) FROM docs) - id) FROM docs;
SELECT id, row_number() OVER w FROM docs;
CREATE TABLE tw (id INTEGER PRIMARY KEY, g TEXT, x INTEGER);
INSERT INTO tw VALUES (1,'a',10),(2,'a',20),(3,'b',10),(4,'a',10),(5,'b',NULL),(6,'c',5),(7,'b',10),(8,'d',1);
SELECT count(*), row_number() OVER () FROM tw;
SELECT g, count(*) AS n, rank() OVER (ORDER BY count(*) DESC) FROM tw GROUP BY g;
SELECT g, sum(x), dense_rank() OVER (ORDER BY sum(x)) AS dr FROM tw GROUP BY g ORDER BY dr DESC, g;
SELECT g, count(*), row_number() OVER (ORDER BY g DESC) FROM tw GROUP BY g HAVING count(*) > 1;
SELECT g, max(x), rank() OVER (PARTITION BY count(*) ORDER BY max(x)) FROM tw GROUP BY g;
SELECT g, count(*), row_number() OVER (ORDER BY count(*), g) AS r FROM tw GROUP BY g ORDER BY r LIMIT 2 OFFSET 1;
SELECT g, rank() OVER (ORDER BY g) FROM tw GROUP BY g;
SELECT abs(1) over;
SELECT abs(-2) AS over, abs(3) over FROM (SELECT 1);
