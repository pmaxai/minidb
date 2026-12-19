-- x IN (SELECT …) and long constant IN lists use a hash set once the same
-- values are tested twice; affinities, NULLs and 1 = 1.0 as SQLite.
CREATE TABLE t (i INTEGER, s TEXT, x);
INSERT INTO t VALUES (1, '1', 1), (2, '2.0', 2.0), (3, 'a', 'a'), (NULL, NULL, NULL), (10, '10', x'3130'), (4, '4', '4');
CREATE TABLE u (k, ki INTEGER, kt TEXT);
INSERT INTO u VALUES (1, 1, '1'), (2.0, 2, '2'), ('a', NULL, 'a'), ('10', 10, '10'), (x'3130', 11, '11'), (5, 5, '5'), (6, 6, '6'), (7, 7, '7'), (8, 8, '8');
SELECT i, i IN (SELECT k FROM u), s IN (SELECT k FROM u), x IN (SELECT k FROM u) FROM t;
SELECT i, i IN (SELECT ki FROM u), s IN (SELECT ki FROM u), x IN (SELECT ki FROM u) FROM t;
SELECT i, i NOT IN (SELECT kt FROM u), s NOT IN (SELECT kt FROM u), x NOT IN (SELECT kt FROM u) FROM t;
SELECT i, i IN (SELECT ki FROM u WHERE ki IS NOT NULL), x IN (SELECT k FROM u WHERE u.ki < t.i + 3) FROM t;
SELECT i, s IN (1, 2, '3', 4.0, 5, 6, 7, 8, 'a', NULL), x NOT IN (1, 2, 3, 4, 5, 6, 7, 8, 9, '10') FROM t;
