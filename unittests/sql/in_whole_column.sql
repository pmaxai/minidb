-- x IN (SELECT col FROM t) and EXISTS by lookups while they are few, by a set after that (subquery.c)
CREATE TABLE big (id INTEGER PRIMARY KEY, k INT, s TEXT, r);
INSERT INTO big SELECT value, value * 3, 'v' || value, value % 5 FROM (WITH RECURSIVE g(value) AS (SELECT 1 UNION ALL SELECT value + 1 FROM g WHERE value < 6000) SELECT value FROM g);
CREATE INDEX big_k ON big(k);
CREATE INDEX big_s ON big(s);
CREATE TABLE few (id INTEGER PRIMARY KEY, k INT, s TEXT, x);
INSERT INTO few VALUES (1, 3, 'v3', 3), (2, 4, 'V3', '3'), (3, NULL, NULL, NULL), (4, 18000, 'v6000', 3.0), (5, 18003, 'v6001', x'33');
SELECT id, k IN (SELECT k FROM big), k NOT IN (SELECT k FROM big), s IN (SELECT s FROM big) FROM few;
SELECT id, x IN (SELECT k FROM big), x IN (SELECT id FROM big), k IN (SELECT id FROM big), x IN (SELECT s FROM big) FROM few;
SELECT id FROM few WHERE NOT EXISTS (SELECT 1 FROM big WHERE big.k = few.k);
SELECT id FROM few WHERE EXISTS (SELECT 1 FROM big WHERE big.k = few.k AND big.r < 4);
SELECT count(*), sum(k) FROM big b WHERE b.id IN (SELECT k FROM big);
SELECT count(*) FROM big b WHERE b.id NOT IN (SELECT k FROM big);
SELECT count(*) FROM big b WHERE EXISTS (SELECT 1 FROM big WHERE big.k = b.id AND big.r <> 2);
INSERT INTO big VALUES (7000, NULL, 'null', 0);
SELECT id, k IN (SELECT k FROM big), k NOT IN (SELECT k FROM big) FROM few;
SELECT count(*) FROM big b WHERE b.id NOT IN (SELECT k FROM big);
SELECT id FROM few WHERE k IN (SELECT nope FROM big);
SELECT id, k IN (SELECT k FROM big ORDER BY id LIMIT 3), k IN (SELECT max(k) FROM big), k IN (SELECT -k FROM big) FROM few;
