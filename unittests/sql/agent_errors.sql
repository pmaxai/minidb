-- Stage 9: aggregates misused are reported before any row is read (as
-- SQLite at prepare), and CHECK failures show the values they read.
CREATE TABLE t (a INTEGER, b INTEGER CHECK (b >= 0), lo INT, hi INT, CHECK (lo < hi));
SELECT a FROM t WHERE count(*) > 1;
SELECT a FROM t ORDER BY count(*);
SELECT a FROM t ORDER BY sum(a) + 1;
DELETE FROM t WHERE sum(a) > 0;
UPDATE t SET a = 1 WHERE max(a) > 0;
SELECT count(*) FROM t ORDER BY count(*);
SELECT a FROM t GROUP BY a ORDER BY count(*);
SELECT a FROM t WHERE max(a, 1) > 0 ORDER BY min(a, 2);
INSERT INTO t VALUES (1, -1, 1, 2);
INSERT INTO t VALUES (1, 1, 3, 2);
CREATE TABLE w (a TEXT GENERATED ALWAYS AS (nosuchfn(b)) STORED, b TEXT);
CREATE TABLE w2 (a INT CHECK (nosuchfn(a) > 0));
CREATE TABLE w3 (a INT DEFAULT (nosuchfn(1)));
CREATE TABLE w4 (a TEXT GENERATED ALWAYS AS (nosuchcol + 1) STORED, b TEXT);
CREATE TABLE w5 (a INT,
   b INT, CHECK (a > nosuchcol));
CREATE TABLE w6 (a INT CHECK (count(*) > 0));
CREATE TABLE w7 (a INT, b INT GENERATED ALWAYS AS (a + 1) STORED, CHECK (b > a));
SELECT name FROM minidb_schema ORDER BY name;
