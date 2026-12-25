-- The next rowid is one more than the largest there is, also below zero
CREATE TABLE t (id INTEGER PRIMARY KEY, k TEXT UNIQUE, a INT);
INSERT INTO t (id, a) VALUES (-3, 9), (NULL, 17), (NULL, 3) ON CONFLICT (k) DO UPDATE SET a = 0;
SELECT id, a FROM t;
INSERT INTO t (id, a) VALUES (NULL, 1), (7, 2), (NULL, 3) ON CONFLICT DO NOTHING;
SELECT id, a FROM t;
CREATE TABLE u (id INTEGER PRIMARY KEY AUTOINCREMENT, k TEXT UNIQUE, a INT);
INSERT INTO u (id, a) VALUES (-3, 9), (NULL, 17) ON CONFLICT (k) DO UPDATE SET a = 0;
SELECT id, a FROM u;
