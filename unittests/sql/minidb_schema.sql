-- minidb_schema (stage 9): tables and named indexes (incl. vector indexes)
-- with type, name, table_name and sql rebuilt from the catalog.
CREATE TABLE users (id INTEGER PRIMARY KEY, email TEXT UNIQUE NOT NULL, name TEXT DEFAULT 'x', v VECTOR(3), CHECK (length(name) > 0));
CREATE INDEX users_name ON users(name);
CREATE UNIQUE INDEX "odd name" ON users(name, email);
CREATE VECTOR INDEX users_v ON users(v) METRIC cosine;
CREATE TABLE a (x, y, PRIMARY KEY (x, y), z AS (x + y));
SELECT * FROM minidb_schema;
SELECT type, name, table_name FROM minidb_schema WHERE type = 'index' ORDER BY name;
ALTER TABLE a ADD COLUMN w TEXT;
DROP INDEX users_name;
SELECT name, sql FROM minidb_schema WHERE name IN ('a', 'users_name');
BEGIN;
DROP TABLE a;
SELECT type, name FROM minidb_schema;
ROLLBACK;
SELECT type, name FROM minidb_schema;
SELECT * FROM minidb_schem;
