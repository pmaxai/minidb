-- scalar subqueries compare with the affinity of their first result column (SQLite sqlite3ExprAffinity of TK_SELECT)
CREATE TABLE a(x, i INTEGER, t TEXT); CREATE TABLE b(t TEXT, i INTEGER, z);
INSERT INTO a VALUES (5, 5, '5'), ('7', 7, '7'), (NULL, NULL, NULL);
INSERT INTO b VALUES ('5', 5, 5), ('7', 7, '7');
SELECT (SELECT coalesce(x,x) FROM a) = (SELECT t FROM b);
SELECT (SELECT x FROM a) = (SELECT t FROM b);
SELECT (SELECT i FROM a) = (SELECT t FROM b);
SELECT (SELECT t FROM a LIMIT 1) = (SELECT i FROM b LIMIT 1);
SELECT (SELECT t FROM a LIMIT 1) = 5;
SELECT (SELECT i FROM a LIMIT 1) = '5';
SELECT (SELECT CAST(x AS TEXT) FROM a LIMIT 1) = 5;
SELECT t, (SELECT i FROM a WHERE a.i = b.i) = t FROM b;
SELECT count(*) FROM b WHERE z = (SELECT t FROM a LIMIT 1);
SELECT count(*) FROM b WHERE t = (SELECT i FROM a LIMIT 1);
SELECT count(*) FROM b WHERE i = (SELECT t FROM a LIMIT 1);
SELECT (SELECT (SELECT i FROM a LIMIT 1)) = '5';
SELECT (SELECT * FROM (SELECT i FROM a) LIMIT 1) = '5';
SELECT (SELECT i FROM a UNION SELECT 9) = '5';
