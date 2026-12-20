-- LIMIT / OFFSET take integers (SQLite: "datatype mismatch" otherwise);
-- constant MATCH queries are checked before any row is read; window
-- functions without OVER are misused (all as sqlite3 3.53).
CREATE TABLE t (id INTEGER PRIMARY KEY, a TEXT);
INSERT INTO t VALUES (1, 'a'), (2, 'b'), (3, 'c');
SELECT id FROM t LIMIT 'abc';
SELECT id FROM t LIMIT 1.5;
SELECT id FROM t LIMIT NULL;
SELECT id FROM t LIMIT X'01';
SELECT id FROM t LIMIT 1e300;
SELECT id FROM t ORDER BY id LIMIT '2';
SELECT id FROM t ORDER BY id LIMIT ' 2 ';
SELECT id FROM t ORDER BY id LIMIT 2.0;
SELECT id FROM t ORDER BY id LIMIT -1;
SELECT id FROM t ORDER BY id LIMIT 1 OFFSET 1.0;
SELECT id FROM t LIMIT 1 OFFSET 'x';
SELECT id FROM t UNION SELECT 9 LIMIT NULL;
SELECT id FROM t UNION SELECT 9 ORDER BY 1 LIMIT '1';
CREATE VIRTUAL TABLE f USING fts5(x);
SELECT * FROM f WHERE f MATCH 'a AND';
SELECT * FROM f WHERE f MATCH 'nosuchcol: a';
SELECT * FROM f('"a');
SELECT * FROM f WHERE f MATCH 'a';
SELECT row_number() FROM t;
SELECT id, rank() OVER (ORDER BY id) FROM t ORDER BY id;
