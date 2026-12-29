-- DO UPDATE and RETURNING with subqueries: on tables that stay as they are, on the one that changes, and on one that a trigger changes
CREATE TABLE a(id INTEGER PRIMARY KEY, v INT, u INT UNIQUE);
CREATE TABLE b(id INTEGER PRIMARY KEY, w INT);
INSERT INTO b VALUES (1, 10), (2, 20), (3, 30);
INSERT INTO a VALUES (1, 1, 1), (2, 2, 2);
CREATE VIEW va AS SELECT * FROM a;
INSERT INTO a VALUES (1, 5, 7), (2, 6, 8), (3, 7, 9), (3, 8, 10) ON CONFLICT(id) DO UPDATE SET v = v + excluded.v + (SELECT w FROM b WHERE b.id = excluded.id) RETURNING id, v, (SELECT sum(w) FROM b WHERE b.id <= a.id);
INSERT INTO a VALUES (1, 5, 7), (2, 6, 8), (3, 7, 9) ON CONFLICT(id) DO UPDATE SET v = (SELECT sum(v) FROM va) RETURNING id, v;
INSERT INTO a VALUES (1, 5, 7), (2, 6, 8), (3, 7, 9) ON CONFLICT(id) DO UPDATE SET v = (SELECT sum(v) FROM a WHERE a.id <> excluded.id) WHERE EXISTS (SELECT 1 FROM b WHERE b.id = excluded.id AND w > 10) RETURNING id, v;
CREATE TRIGGER tr AFTER UPDATE ON a BEGIN UPDATE b SET w = w + 1; END;
INSERT INTO a VALUES (1, 5, 7), (2, 6, 8), (3, 7, 9) ON CONFLICT(id) DO UPDATE SET v = (SELECT sum(w) FROM b WHERE b.id >= excluded.id) RETURNING id, v;
SELECT * FROM a;
SELECT * FROM b;
