-- What an index on an expression names is no place in the text of the trigger or view that a RENAME looks at.
CREATE TABLE log(o);
CREATE TABLE t(x1, d, f);
CREATE INDEX i ON t (coalesce(f, 3.5));
CREATE INDEX j ON t (d) WHERE f IS NOT NULL;
CREATE VIEW v AS SELECT max(t.x1) AS m, f FROM t WHERE f > 0 GROUP BY f ORDER BY f;
CREATE TRIGGER g BEFORE INSERT ON t WHEN new.x1 > 1 BEGIN INSERT INTO log(o) SELECT max(t.x1) FROM t GROUP BY f; INSERT INTO log(o) SELECT max(t.d) FROM t WHERE f = 1 GROUP BY d; END;
ALTER TABLE t RENAME COLUMN f TO e;
ALTER TABLE t RENAME COLUMN d TO f;
SELECT name, sql FROM sqlite_schema ORDER BY name;
INSERT INTO t VALUES (1, 2, 3), (4, 5, 6), (7, 8, 1);
INSERT INTO t VALUES (2, 2, 1);
SELECT * FROM log;
SELECT * FROM v;
