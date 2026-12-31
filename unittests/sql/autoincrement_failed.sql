-- an upsert whose DO UPDATE fails does not use up a number of an AUTOINCREMENT
CREATE TABLE a(id INTEGER PRIMARY KEY AUTOINCREMENT, r INT UNIQUE, n INT);
INSERT INTO a(r, n) VALUES (1, 1), (2, 2), (3, 3);
INSERT INTO a(r, n) VALUES (1, 5) ON CONFLICT (r) DO UPDATE SET r = 2;
SELECT * FROM sqlite_sequence;
INSERT INTO a(r, n) VALUES (1, 5) ON CONFLICT (r) DO UPDATE SET n = 9;
SELECT * FROM sqlite_sequence;
INSERT INTO a(r, n) VALUES (4, 4) RETURNING id;
