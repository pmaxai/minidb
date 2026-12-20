-- embed() keeps recent results per model (two generations of 512 texts):
-- a repeated text, the same text with another model, and texts embedded
-- again after 1200 others (evicted, then recomputed) must give exactly
-- the vectors of the first computation.
CREATE TABLE q (id INTEGER PRIMARY KEY, body TEXT);
INSERT INTO q (body) VALUES ('the cat sat on the mat'), ('a dog barked at night'), ('');
CREATE TABLE f (id INTEGER PRIMARY KEY, v VECTOR(384), p VECTOR(256));
INSERT INTO f SELECT id, embed(body), embed(body, 'potion') FROM q;
SELECT q.id, vec_distance_l2(f.v, embed(q.body)), vec_distance_l2(f.p, embed(q.body, 'potion')) FROM q JOIN f ON f.id = q.id;
SELECT vec_distance_l2(embed('x y z'), embed('x y z')), vec_distance_l2(embed('x y z', 'potion'), embed('x y z', 'potion'));
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 1200)
SELECT count(*), count(DISTINCT vec_dims(embed('text number ' || i, 'potion'))) FROM n;
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 600)
SELECT count(*), sum(vec_dims(embed('row ' || (i % 3), 'potion'))) FROM n;
SELECT q.id, vec_distance_l2(f.v, embed(q.body)), vec_distance_l2(f.p, embed(q.body, 'potion')) FROM q JOIN f ON f.id = q.id;
SELECT vec_distance_cosine(embed('the cat sat on the mat'), embed('the cat sat on the hat')) > 0;
