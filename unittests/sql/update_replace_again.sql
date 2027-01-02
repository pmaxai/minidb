-- OR REPLACE: a row moved onto the key of a later one is changed again when that one has its turn
-- (a subquery that depends on no row has run once by then, others see the rows as they are now)
CREATE TABLE r (id INTEGER PRIMARY KEY, n INT, m INT DEFAULT 0);
INSERT INTO r VALUES (1, 0, 0), (2, 0, 0), (3, 0, 0), (7, 0, 0);
UPDATE OR REPLACE r SET id = CASE WHEN id < 100 THEN id + 1 ELSE id END;
SELECT * FROM r;
CREATE TABLE r1 (id INTEGER PRIMARY KEY, n INT, m INT DEFAULT 0);
INSERT INTO r1 VALUES (1, 0, 0), (2, 0, 0), (3, 0, 0), (7, 0, 0);
UPDATE OR REPLACE r1 SET id = id + (id BETWEEN 1 AND 50), n = n + 1;
SELECT * FROM r1;
CREATE TABLE r2 (id INTEGER PRIMARY KEY, n INT, m INT DEFAULT 0);
INSERT INTO r2 VALUES (1, 0, 0), (2, 0, 0), (3, 0, 0), (7, 0, 0);
UPDATE OR REPLACE r2 SET id = id + 1, m = m + 1, n = n * 10 + (SELECT count(*) FROM r2 x WHERE x.m > r2.m);
SELECT * FROM r2;
CREATE TABLE r3 (id INTEGER PRIMARY KEY, n INT, m INT DEFAULT 0);
INSERT INTO r3 VALUES (1, 0, 0), (2, 0, 0), (3, 0, 0), (7, 0, 0);
UPDATE OR REPLACE r3 SET id = id + 1, m = m + 1, n = n * 10 + (SELECT count(*) FROM r3 x WHERE x.m < 1);
SELECT * FROM r3;
CREATE TABLE r4 (id INTEGER PRIMARY KEY, n INT, m INT DEFAULT 0);
INSERT INTO r4 VALUES (1, 0, 0), (2, 0, 0), (3, 0, 0), (7, 0, 0);
UPDATE OR REPLACE r4 SET id = id + 1, m = m + 1, n = n * 10 + EXISTS (SELECT 1 FROM r4 x WHERE x.m > 0);
SELECT * FROM r4;
CREATE TABLE r5 (id INTEGER PRIMARY KEY, n INT, m INT DEFAULT 0);
INSERT INTO r5 VALUES (1, 0, 0), (2, 0, 0), (3, 0, 0), (7, 0, 0);
UPDATE OR REPLACE r5 SET id = id + 1, m = m + 1, n = n * 10 + (1 IN (SELECT m FROM r5));
SELECT * FROM r5;
CREATE TABLE r6 (id INTEGER PRIMARY KEY, n INT, m INT DEFAULT 0);
INSERT INTO r6 VALUES (1, 0, 0), (2, 0, 0), (3, 0, 0), (7, 0, 0);
UPDATE OR REPLACE r6 SET id = id + 1, n = n * 10 + id IN (2, 3);
SELECT * FROM r6;
CREATE TABLE w (id INT, b INT, n INT, m INT DEFAULT 0, PRIMARY KEY (b, id)) WITHOUT ROWID;
INSERT INTO w VALUES (10, 9, 0, 0), (10, 10, 0, 0), (11, 10, 0, 0);
UPDATE OR REPLACE w SET n = (SELECT count(*) FROM w x WHERE x.m > w.m), m = m + 1, b = CASE b WHEN 9 THEN 10 ELSE b + 1 END;
SELECT * FROM w;
WITH map(old, new) AS (VALUES (11, 12), (10, 11), (12, 10)) UPDATE OR REPLACE w SET id = (SELECT new FROM map WHERE old = id), n = n + 1;
SELECT * FROM w;
-- UPDATE … FROM: the new values are made before the first change, and go to the row that has the key by then
CREATE TABLE f (id INTEGER PRIMARY KEY, a INT, c TEXT);
CREATE TABLE u (k INT, d INT);
INSERT INTO f VALUES (1, 5, 'x'), (2, 4, 'y'), (3, 1, 'z'), (8, 1, 'w');
INSERT INTO u VALUES (1, 1), (4, 2), (5, 1);
UPDATE OR REPLACE f SET id = id + u.d, c = c || u.d FROM u WHERE u.k = f.a;
SELECT * FROM f;
-- a row that REPLACE deleted is not counted, whatever the subquery reads of it
CREATE TABLE d (id INT PRIMARY KEY, a INT);
INSERT INTO d VALUES (2, 2), (1, 1), (3, 0);
UPDATE OR REPLACE d SET id = id + (SELECT count(*) FROM d x WHERE x.a > d.a);
SELECT * FROM d ORDER BY id;
