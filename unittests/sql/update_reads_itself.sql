-- An UPDATE whose SET reads the table, row after row
-- a crash until 2 Jan 2027: the subquery's plan pointed into the values of the index on an expression, made anew by each row
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, b INT UNIQUE, c TEXT, n INT, m INT DEFAULT 0);
CREATE INDEX i0 ON t (a, c COLLATE NOCASE, abs(b));
INSERT INTO t (id, a, b, c) VALUES (6, 5, -12, 'c1'), (18, 8, -6, 'C2'), (2, 5, 11, 'a4'), (10, 8, -1, 'C2'), (11, 0, 2, 'd1'), (13, 9, 5, 'B5');
UPDATE OR IGNORE t SET b = (SELECT count(*) FROM t x WHERE x.m > 0) + coalesce(b, 0) - 3, m = 1 WHERE a > 3 AND a + b > 6;
SELECT * FROM t ORDER BY id;
UPDATE OR IGNORE t SET id = id + EXISTS (SELECT 1 FROM t x WHERE x.a = t.b);
SELECT * FROM t ORDER BY id;
UPDATE t SET b = b + 100, n = (SELECT count(*) FROM t x WHERE abs(x.b) > abs(t.b));
SELECT * FROM t ORDER BY id;
-- a row that OR IGNORE leaves as it is counts as it is for the rows after it
CREATE TABLE g (id INTEGER PRIMARY KEY, a INT, n INT);
INSERT INTO g VALUES (1, 5, 0), (2, 7, 0), (3, 7, 0), (4, 4, 0), (6, 6, 0);
UPDATE OR IGNORE g SET id = id + 1, n = (SELECT count(*) FROM g x WHERE x.a > g.a), a = a + 1;
SELECT * FROM g;
-- … and one that OR REPLACE deletes is gone
UPDATE OR REPLACE g SET id = id + 1, n = (SELECT group_concat(x.id || ':' || x.a, ' ') FROM g x WHERE x.id <> g.id), a = a + 1;
SELECT * FROM g;
-- generated columns of rows changed before
CREATE TABLE v (id INTEGER PRIMARY KEY, a INT, s INT, g AS (a * 10), h AS (g + 1) STORED);
INSERT INTO v (id, a) VALUES (1, 1), (2, 2), (3, 3);
UPDATE v SET a = a + 1, s = (SELECT sum(x.g) * 1000 + sum(x.h) FROM v x WHERE x.id <> v.id);
SELECT * FROM v;
-- a NULL that would fail, in a row that another one replaces before its turn
CREATE TABLE z (id INTEGER PRIMARY KEY, b INT);
INSERT INTO z VALUES (1, 1), (2, NULL), (5, 7);
UPDATE OR REPLACE z SET id = id + (b IN (1, 2));
SELECT * FROM z;
INSERT INTO z VALUES (8, NULL);
UPDATE OR REPLACE z SET id = id + (b IN (1, 2));
SELECT * FROM z;
