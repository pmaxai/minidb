-- UPDATE OR REPLACE gives a parent the key of another row, which goes: what refers to that one is set NULL
-- (or deleted) before what refers to the changed row follows it
PRAGMA foreign_keys = ON;
CREATE TABLE d(id INTEGER PRIMARY KEY, n INT);
CREATE TABLE e(id INTEGER PRIMARY KEY, did INT REFERENCES d(id) ON DELETE SET NULL ON UPDATE CASCADE);
CREATE TABLE f(id INTEGER PRIMARY KEY, did INT REFERENCES d(id) ON DELETE CASCADE ON UPDATE CASCADE);
INSERT INTO d VALUES (1, 1), (2, 2), (3, 3), (5, 5), (7, 7), (9, 9);
INSERT INTO e SELECT id * 10, id FROM d;
INSERT INTO f SELECT id * 100, id FROM d;
UPDATE OR REPLACE d SET id = id + 1 WHERE id = 2;
SELECT * FROM e;
SELECT * FROM f;
UPDATE OR REPLACE d SET id = id + 2 WHERE id IN (5, 7);
SELECT * FROM d;
SELECT * FROM e;
SELECT * FROM f;
