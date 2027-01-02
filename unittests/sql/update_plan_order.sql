-- OR IGNORE leaves out the row that comes second: the order is the one of SQLite's plan
CREATE TABLE w(a INT PRIMARY KEY, b REAL, c, d) WITHOUT ROWID;
CREATE UNIQUE INDEX w0 ON w(b);
CREATE INDEX w1 ON w(c, d);
INSERT INTO w VALUES (22, 7, 17, 2), (25, 17, -3, NULL), (32, 4, 17, 27), (40, 1, 6.5, 1);
-- by the key a, not by w1: it would have to find each row that it changes
UPDATE OR IGNORE w SET b = c WHERE a > 5 AND c < 20;
SELECT * FROM w ORDER BY a;
-- by w1, which the whole of is walked
UPDATE OR IGNORE w SET b = 50 WHERE c + 0 < 20;
SELECT * FROM w ORDER BY a;
CREATE TABLE p(id INT PRIMARY KEY, a INT, b INT);
CREATE INDEX p0 ON p(b, a DESC);
CREATE UNIQUE INDEX p1 ON p(abs(b)) WHERE b IS NOT NULL;
INSERT INTO p VALUES (1, 1, 5), (2, 2, -7), (3, 3, 1), (9, 4, NULL), (6, 4, 3);
-- by p0, not by the partial index p1
UPDATE OR IGNORE p SET id = id + 1 WHERE b IS NOT NULL;
SELECT * FROM p ORDER BY b;
