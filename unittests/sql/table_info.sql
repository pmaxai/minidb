-- PRAGMA table_info and pragma_table_info() as SQLite: declared types as
-- written, NOT NULL, DEFAULT texts (outer parentheses dropped), the
-- position in the primary key, generated columns left out, a view's
-- columns with the types of the columns they are, nothing for an unknown
-- name.
CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT NOT NULL DEFAULT 'x', b REAL DEFAULT (1+2), c VARCHAR(10) DEFAULT CURRENT_TIMESTAMP, d, e INT DEFAULT -5, g TEXT GENERATED ALWAYS AS (a || 'z') STORED);
CREATE TABLE k (x TEXT, y INT, z, PRIMARY KEY (y, x));
CREATE TABLE s (name TEXT PRIMARY KEY, v DEFAULT 'it''s', w INTEGER DEFAULT +7, q TEXT COLLATE NOCASE NOT NULL, r DEFAULT ((1) + (2)));
CREATE VIEW v AS SELECT id, a AS aa, b + 1 FROM t;
CREATE VIEW v2 (p, q) AS SELECT x, y FROM k;
PRAGMA table_info(t);
PRAGMA table_info("k");
PRAGMA table_info('s');
PRAGMA table_info(v);
PRAGMA table_info(v2);
PRAGMA table_info(nosuch);
PRAGMA TABLE_INFO(T);
SELECT * FROM pragma_table_info('k');
SELECT name, type FROM pragma_table_info('k') WHERE pk > 0 ORDER BY pk;
SELECT count(*) FROM pragma_table_info('nosuch');
