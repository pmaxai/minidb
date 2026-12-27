-- x IN (SELECT …) where the list depends on the row of the query around, not on the one tested.
CREATE TABLE q (id INTEGER PRIMARY KEY, g INT);
CREATE TABLE c (id INTEGER PRIMARY KEY, k INT, s TEXT);
CREATE TABLE f (q INT, x INT, t TEXT);
INSERT INTO q VALUES (1, 2), (2, 1), (3, 2), (4, 9), (5, 1);
INSERT INTO c WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 600) SELECT i, i % 40, 's' || i % 7 FROM n;
INSERT INTO f WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 400) SELECT i % 4, i * 3, 's' || i % 5 FROM n;
INSERT INTO f VALUES (5, NULL, NULL), (5, 7, 's1');
CREATE INDEX c_k ON c (k);
SELECT q.id, (SELECT count(*) FROM c WHERE c.id IN (SELECT f.x FROM f WHERE f.q = q.id)) FROM q;
SELECT q.id, (SELECT count(*) FROM c WHERE c.id NOT IN (SELECT f.x FROM f WHERE f.q = q.id)) FROM q;
SELECT q.id, (SELECT sum(c.id) FROM c WHERE c.k IN (SELECT f.x FROM f WHERE f.q = q.g)) FROM q;
SELECT q.id, (SELECT sum(c.id) FROM c WHERE c.k + 1 IN (SELECT f.x FROM f WHERE f.q = q.g)) FROM q;
SELECT q.id, (SELECT max(c.id) FROM c WHERE c.s IN (SELECT f.t FROM f WHERE f.q = q.id AND f.x > 100)) FROM q;
SELECT q.id, (SELECT count(*) FROM c WHERE (c.id, c.s) IN (SELECT f.x, f.t FROM f WHERE f.q = q.id)) FROM q;
SELECT q.id, (SELECT count(*) FROM c JOIN q p ON p.id = c.k WHERE c.id IN (SELECT f.x FROM f WHERE f.q = q.id)) FROM q;
SELECT q.id, (SELECT count(*) FROM c JOIN q p ON p.id = c.k AND p.g IN (SELECT f.q FROM f WHERE f.x = q.id * 9)) FROM q;
SELECT q.id FROM q WHERE EXISTS (SELECT 1 FROM c WHERE c.id IN (SELECT f.x FROM f WHERE f.q = q.id) AND c.k = 39);
SELECT q.id, (SELECT count(*) FROM c WHERE c.id IN (SELECT f.x FROM f WHERE f.q = q.id AND f.x < c.k * 9)) FROM q;
