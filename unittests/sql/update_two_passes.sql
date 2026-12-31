-- an UPDATE by an index whose generated column or expression changes goes over the rows in the table's order (SQLite collects them first)
CREATE TABLE t (a INT PRIMARY KEY, b TEXT, g AS (lower(b)) STORED UNIQUE) WITHOUT ROWID;
INSERT INTO t (a, b) VALUES (3, 'K9'), (4, 'K1'), (503, '3'), (504, '4');
UPDATE t SET b = a;
UPDATE OR IGNORE t SET b = a;
SELECT * FROM t;
CREATE TABLE u (id INTEGER PRIMARY KEY, b INT, n INT, m INT DEFAULT 0);
CREATE INDEX ub ON u (abs(b));
INSERT INTO u (id, b) VALUES (1, 9), (2, -7), (3, 5), (4, -3), (5, 1);
UPDATE u SET n = (SELECT count(*) FROM u x WHERE x.m > 0), m = 1 WHERE abs(b) > 2;
SELECT id, b, n FROM u;
UPDATE u SET m = 0;
UPDATE u SET n = (SELECT count(*) FROM u x WHERE x.m > 0), m = 1, b = b + 1 WHERE abs(b) > 2;
SELECT id, b, n FROM u;
DROP INDEX ub;
CREATE INDEX ub ON u (b) WHERE n > 0;
UPDATE u SET m = 0;
UPDATE u SET n = 9 - (SELECT count(*) FROM u x WHERE x.m > 0), m = 1 WHERE b > -9 AND n > 0;
SELECT id, b, n FROM u;
