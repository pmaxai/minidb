-- WINDOW name AS (…) clauses (after HAVING) and OVER name, also over GROUP BY, in ORDER BY and compounds; unknown names are errors; abs(x) over FROM t still has the alias over
CREATE TABLE t (id INTEGER PRIMARY KEY, g TEXT, x INTEGER);
INSERT INTO t VALUES (1,'a',10),(2,'a',20),(3,'b',10),(4,'a',10),(5,'b',NULL),(6,'c',5),(7,'b',10);
SELECT id, row_number() OVER w, rank() OVER w, lag(x) OVER w FROM t WINDOW w AS (PARTITION BY g ORDER BY x, id) ORDER BY id;
SELECT id, rank() OVER a, dense_rank() OVER b FROM t WINDOW a AS (ORDER BY x), b AS (ORDER BY g DESC) ORDER BY id;
SELECT g, count(*), rank() OVER w FROM t GROUP BY g HAVING count(*) > 0 WINDOW w AS (ORDER BY count(*) DESC) ORDER BY g;
SELECT id, row_number() OVER nope FROM t;
SELECT abs(x) over FROM t ORDER BY 1 LIMIT 2;
SELECT id, ntile(2) OVER w FROM t WINDOW w AS () ORDER BY id;
SELECT id FROM t WINDOW w AS (ORDER BY x) ORDER BY id LIMIT 2;
SELECT id, row_number() OVER w FROM t WHERE x > 5 WINDOW w AS (ORDER BY id DESC) ORDER BY row_number() OVER w;
SELECT id, row_number() OVER w FROM t WINDOW w AS (ORDER BY id) UNION ALL SELECT 0, 0 ORDER BY 1;
