-- Found by tools/probe_self_change.py: last_insert_rowid() after an INSERT
-- that failed on a later row; an ON CONFLICT clause is checked also when no
-- row is inserted; RETURNING lists new rows that a later one replaced.
CREATE TABLE t(id INTEGER PRIMARY KEY, u INT UNIQUE ON CONFLICT REPLACE, d TEXT, w INT);
INSERT INTO t VALUES (1, 10, 'a', 1), (5, 50, 'e', 5);
INSERT INTO t VALUES (7, 70, 'g', 7), (8, 80, 'h', 8), (5, 1, 'x', 1);
SELECT last_insert_rowid(), changes(), (SELECT count(*) FROM t);
INSERT INTO t VALUES (5, 1, 'x', 1);
SELECT last_insert_rowid(), changes();
INSERT INTO t SELECT id + 20, u, d, w FROM t WHERE 0 ON CONFLICT (w) DO NOTHING;
INSERT INTO t SELECT id + 20, u, d, w FROM t WHERE 0 ON CONFLICT (id) DO UPDATE SET nope = 1;
INSERT INTO t SELECT id + 20, u, d, w FROM t WHERE 0 ON CONFLICT (id) DO UPDATE SET d = excluded.nope;
INSERT INTO t SELECT id + 20, u, d, w FROM t WHERE 0 ON CONFLICT (id) DO UPDATE SET d = 1 WHERE t.nope;
INSERT INTO t(u, d) VALUES (90, 'p'), (91, 'q'), (90, 'r'), (50, 's') RETURNING id, u, d;
SELECT * FROM t ORDER BY id;
UPDATE t SET u = 7 WHERE id > 5 RETURNING id, u, d;
SELECT * FROM t ORDER BY id;
UPDATE OR REPLACE t SET id = 3 WHERE u IN (7, 10) RETURNING id, u, d;
SELECT * FROM t ORDER BY id;
