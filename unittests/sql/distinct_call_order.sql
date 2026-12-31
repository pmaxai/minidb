-- a lone aggregate with DISTINCT: its values come sorted if an index has them so, as in SQLite
CREATE TABLE p (id INTEGER PRIMARY KEY, cat TEXT, price INT);
INSERT INTO p VALUES (1, 'b', 5), (2, 'a', 7), (3, 'c', 1), (4, 'a', 2), (5, 'b', 9), (6, NULL, 3);
SELECT group_concat(DISTINCT cat) FROM p;
CREATE INDEX pc ON p (cat);
SELECT group_concat(DISTINCT cat) FROM p;
SELECT group_concat(DISTINCT cat) FROM p WHERE price > 1;
SELECT json_group_array(DISTINCT cat) FILTER (WHERE price > 2) FROM p;
SELECT group_concat(DISTINCT cat), count(*) FROM p WHERE price > 1;
SELECT price, group_concat(DISTINCT cat) FROM p WHERE price > 1;
DROP INDEX pc;
CREATE INDEX pl ON p (lower(cat)) WHERE price > 1;
SELECT group_concat(DISTINCT lower(cat)) FROM p WHERE price > 1;
SELECT group_concat(DISTINCT cat) FROM p WHERE price > 1;
