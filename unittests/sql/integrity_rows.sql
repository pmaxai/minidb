CREATE TABLE t(id INTEGER PRIMARY KEY, a TEXT COLLATE NOCASE UNIQUE, b TEXT NOT NULL, c, UNIQUE (b, c));
CREATE UNIQUE INDEX low ON t(lower(b), id);
CREATE UNIQUE INDEX some ON t(c) WHERE a = 'x';
INSERT INTO t VALUES (1, 'x', 'p', 1), (2, NULL, 'P', 1), (3, NULL, 'p', NULL), (4, 'y', 'p', NULL), (5, 'z', 'q', 1);
PRAGMA integrity_check;
UPDATE t SET c = c + 1;
DELETE FROM t WHERE id = 1;
PRAGMA integrity_check;
