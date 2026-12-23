-- The query vector of a search from elsewhere in the statement (pinvec.c): a scalar subquery, a one-row table, a row found by its id, an enclosing query's row.
CREATE TABLE docs (id INTEGER PRIMARY KEY, title TEXT);
CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc INT, e VECTOR(2));
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 90) INSERT INTO docs SELECT v, 'doc ' || v FROM g;
WITH RECURSIVE g(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM g WHERE v < 2000) INSERT INTO chunks SELECT v, v * 7 % 97, CASE v WHEN 50 THEN NULL ELSE vector('[' || (v * 37 % 211) || ',' || (v * 53 % 199) || ']') END FROM g;
SELECT id FROM chunks WHERE id <> 7 AND e IS NOT NULL ORDER BY vec_distance_l2(e, (SELECT e FROM chunks WHERE id = 7)), id LIMIT 4;
SELECT b.id, round(vec_distance_l2(a.e, b.e), 3) AS dist FROM chunks a, chunks b WHERE a.id = 7 AND b.id <> a.id AND b.e IS NOT NULL ORDER BY dist, b.id LIMIT 4;
SELECT b.id, d.title FROM chunks a JOIN chunks b ON b.doc <> a.doc JOIN docs d ON d.id = b.doc WHERE a.id = 7 ORDER BY vec_distance_l2(b.e, a.e) NULLS LAST, b.id LIMIT 4;
WITH q AS (SELECT vector('[50,60]') AS v) SELECT c.id FROM chunks c, q ORDER BY vec_distance_l2(c.e, q.v) NULLS LAST LIMIT 4;
WITH q AS (SELECT vector('[50,60]') AS v) SELECT c.id FROM chunks c ORDER BY 1 / (1 + vec_distance_l2(c.e, (SELECT v FROM q))) DESC LIMIT 4;
WITH q AS (SELECT e AS v FROM chunks WHERE id = 7) SELECT count(*) FROM chunks c, q WHERE vec_distance_l2(c.e, q.v) < 9;
SELECT a.id, (SELECT b.id FROM chunks b WHERE b.id <> a.id AND b.e IS NOT NULL ORDER BY vec_distance_l2(b.e, a.e), b.id LIMIT 1) AS nearest FROM chunks a WHERE a.id IN (1, 7, 49, 50, 51);
SELECT a.id, (SELECT round(min(vec_distance_l2(b.e, a.e)), 3) FROM chunks b WHERE b.id <> a.id) AS d, (SELECT count(*) FROM chunks b WHERE vec_distance_l2(b.e, a.e) < 7) AS near FROM chunks a WHERE a.id IN (1, 7, 49, 50, 51);
SELECT id, round(min(vec_distance_l2(e, '[50,60]')), 3) FROM chunks;
SELECT round(max(1 - vec_distance_cosine(e, '[50,60]')), 6), count(*) FROM chunks WHERE doc = 3;
SELECT b.id FROM chunks a, chunks b WHERE a.id = 5000 ORDER BY vec_distance_l2(a.e, b.e) LIMIT 3;
SELECT id FROM chunks ORDER BY vec_distance_l2(e, (SELECT e FROM chunks WHERE id = 5000)), id LIMIT 3;
SELECT id FROM chunks ORDER BY vec_distance_l2(e, (SELECT nosuch FROM chunks)) LIMIT 3;
