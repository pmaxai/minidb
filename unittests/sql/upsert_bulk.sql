-- Upserts of several rows are worked out together (upsert_bulk.c), found by
-- tools/probe_upsert.py: rows that meet each other, rowids that are no
-- integers before any conflict, rowid alone names the table's row,
-- changes() is 0 after any failure, excluded.* after a conflict on the
-- rowid has the values as given, unless a CHECK or a generated column needed
-- them converted before.
CREATE TABLE w(word TEXT PRIMARY KEY, n INT DEFAULT 1, last TEXT);
INSERT INTO w(word, last) VALUES ('a', 1), ('b', 2), ('a', 3), ('c', 4), ('a', 5) ON CONFLICT(word) DO UPDATE SET n = n + 1, last = last || excluded.last;
SELECT rowid, * FROM w;
INSERT INTO w(word, last) VALUES ('d', 6), ('a', 7), ('d', 8), ('b', 9) ON CONFLICT(word) DO UPDATE SET n = w.n + excluded.n, last = excluded.last WHERE w.n < 3;
SELECT rowid, * FROM w;
INSERT INTO w(word) VALUES ('d'), ('e'), ('e') ON CONFLICT DO NOTHING;
SELECT changes(), last_insert_rowid(), count(*) FROM w;
CREATE TABLE t(id INTEGER PRIMARY KEY AUTOINCREMENT, k TEXT UNIQUE, n INT CHECK (n < 50), m REAL, u INT UNIQUE, g AS (id || ':' || n), h AS (length(g)) STORED);
INSERT INTO t(k, n, m) VALUES ('x', 1, 1), ('y', 2, 2), ('x', 3, 3), ('z', 4, 4) ON CONFLICT(k) DO UPDATE SET n = n + excluded.n, m = excluded.m;
SELECT * FROM t;
INSERT INTO t(k, n) VALUES ('q', 1), ('x', 49), ('r', 2) ON CONFLICT(k) DO UPDATE SET n = n + excluded.n;
SELECT changes(), last_insert_rowid(), count(*) FROM t;
INSERT INTO t(id, k, n) VALUES (1, 'n1', 5), ('abc', 'x', 6), (2, 'n2', 7) ON CONFLICT(k) DO NOTHING;
SELECT changes(), last_insert_rowid(), count(*) FROM t;
INSERT INTO t(id, n, m) VALUES (1, 5.0, 7), (2, '6', '8') ON CONFLICT(id) DO UPDATE SET n = excluded.n, u = rowid * 10, k = k || typeof(excluded.n) || excluded.m;
SELECT * FROM t;
INSERT INTO t(k, u, n) VALUES ('p', 20, 1), ('o', 21, 1) ON CONFLICT(k) DO NOTHING;
INSERT INTO t(k, u, n) VALUES ('p', 20, 1), ('o', 21, 1) ON CONFLICT(u) DO UPDATE SET n = 40;
INSERT INTO t(k, u, n) VALUES ('s', 22, 1), (NULL, NULL, 2), (NULL, NULL, 3) ON CONFLICT DO NOTHING RETURNING id, g;
SELECT * FROM t;
SELECT * FROM sqlite_sequence;
INSERT INTO t(k, n) VALUES ('v', abs(-9223372036854775807 - 1)), ('w', 1);
SELECT changes(), total_changes();
CREATE TABLE r(a INT, b AS (rowid * 2));
CREATE TABLE r(id INTEGER PRIMARY KEY, a INT, b AS (id * 2) UNIQUE, c AS (b + a) STORED);
INSERT INTO r(a) VALUES (5), (6) RETURNING *;
INSERT INTO r SELECT NULL, a + 1 FROM r;
SELECT * FROM r;
CREATE TABLE given(id INTEGER PRIMARY KEY, n INT, t TEXT, r REAL, m NUMERIC, b);
INSERT INTO given(id, n) VALUES (1, 1), (2, 2);
INSERT INTO given(id, n, t, r, m) VALUES (1, 5.0, 5.0, 5, '5.0'), (2, '6', 6, '6', 6.0) ON CONFLICT(id) DO UPDATE SET b = typeof(excluded.n) || excluded.n || typeof(excluded.t) || excluded.t || typeof(excluded.r) || excluded.r || typeof(excluded.m) || excluded.m;
SELECT * FROM given;
-- rowids given to a table without an INTEGER PRIMARY KEY
CREATE TABLE plain(name TEXT PRIMARY KEY, n INT);
INSERT INTO plain VALUES ('a', 1), ('b', 2);
INSERT INTO plain(rowid, name, n) VALUES (26174, 'fresh', 33), (14601, 'a', 50), (NULL, 'next', 3) ON CONFLICT(name) DO UPDATE SET n = 12;
INSERT INTO plain(rowid, name, n) VALUES (100, 'q', 33), (200, 'r', 50), (-7, 's', 1) ON CONFLICT(name) DO NOTHING;
SELECT rowid, * FROM plain ORDER BY rowid;
