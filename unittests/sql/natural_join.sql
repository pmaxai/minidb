-- NATURAL [LEFT|INNER] JOIN = USING every common column (checked against SQLite);
-- NATURAL is not taken as a table alias.
CREATE TABLE a (id INTEGER, x TEXT, y INTEGER);
CREATE TABLE b (id INTEGER, y INTEGER, z TEXT);
CREATE TABLE c (q INTEGER);
INSERT INTO a VALUES (1, 'p', 10), (2, 'q', 20), (3, 'r', 30);
INSERT INTO b VALUES (1, 10, 'u'), (2, 99, 'v'), (3, 30, 'w');
INSERT INTO c VALUES (7);
SELECT * FROM a NATURAL JOIN b ORDER BY id;
SELECT * FROM a NATURAL LEFT JOIN b ORDER BY id;
SELECT * FROM a NATURAL JOIN c ORDER BY id;
SELECT a.id, z FROM a NATURAL INNER JOIN b WHERE id > 1;
SELECT * FROM a AS natural_alias JOIN b USING (id) ORDER BY id;
