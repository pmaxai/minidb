-- minidb_schema and --describe list tables and indexes in creation order
-- (as sqlite_schema rowids), whatever kind of index
CREATE TABLE a (id INTEGER PRIMARY KEY, x INT, y TEXT, v VECTOR(2));
CREATE INDEX a_x ON a(x);
CREATE TABLE b (k INT UNIQUE, w TEXT);
CREATE VECTOR INDEX a_v ON a(v) METRIC cosine;
CREATE UNIQUE INDEX a_y ON a(y);
CREATE INDEX b_w ON b(w);
CREATE INDEX a_xy ON a(x, y);
SELECT type, name, table_name FROM minidb_schema;
ALTER TABLE a ADD COLUMN z INT;
ALTER TABLE b RENAME TO bb;
SELECT type, name, table_name FROM minidb_schema;
