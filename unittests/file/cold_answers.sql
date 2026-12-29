-- Answers that were wrong in a process that had not read the table yet (more than 4096 rows)
CREATE TABLE d(id INTEGER PRIMARY KEY, lang TEXT, title TEXT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 5000) INSERT INTO d SELECT i, CASE i % 3 WHEN 0 THEN 'en' WHEN 1 THEN 'de' END, 'title ' || i FROM n;
CREATE TABLE c(id INTEGER PRIMARY KEY, doc INT, kind INT, day INT, body TEXT, v VECTOR(4));
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 9000) INSERT INTO c SELECT i, i * 7 % 6000, i % 13, i % 90, 'text ' || i, vector('[' || (i % 17) || ',' || (i % 19) || ',' || (i % 23) || ',1]') FROM n;
CREATE INDEX c_doc ON c(doc);
CREATE INDEX c_day ON c(day);
CREATE VIRTUAL TABLE f USING fts5(body);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 5000) INSERT INTO f(rowid, body) SELECT i, CASE WHEN i % 1000 = 0 THEN 'rare' ELSE 'often' END || ' word' || (i % 7) || CASE WHEN i % 2000 = 0 THEN ' and more words' ELSE '' END FROM n;
-- process: groups in the order of an index, few of the first ones pass HAVING
SELECT day, count(*) FROM c GROUP BY day HAVING max(day) % 30 = 3 ORDER BY day LIMIT 3;
-- process
SELECT day, count(*) FROM c GROUP BY day HAVING max(day) % 7 = 3 ORDER BY day LIMIT 4;
-- process: a row without a partner on either side, and a condition that needs the left row
SELECT d.id, x.id FROM d FULL JOIN c AS x ON x.doc = d.id AND x.id = 5 WHERE d.lang = 'de' LIMIT 5;
-- process
SELECT count(*), count(d.id), count(c.id) FROM d FULL JOIN c ON c.doc = d.id AND c.kind = 1 WHERE d.lang = 'en' AND d.id < 100;
-- process: a condition with a query of its own on the other table's row
SELECT c.id, d.title FROM d JOIN c ON d.id = c.doc WHERE (SELECT e.lang FROM d AS e WHERE e.id = c.doc) = 'en' AND d.lang = 'en' LIMIT 4;
-- process: a rounded rank in the order of a join
SELECT f.rowid, d.title FROM f JOIN d ON d.id = f.rowid WHERE f MATCH 'word3' ORDER BY round(bm25(f), 2), d.title LIMIT 4;
-- process
SELECT d.title FROM d JOIN f ON d.id = f.rowid WHERE f MATCH 'word3' ORDER BY round(bm25(f), 1), d.id LIMIT 4;
-- process: the nearest row of each group
SELECT d.lang, min(vec_distance_l2(c.v, '[3,4,5,1]')) FROM c JOIN d ON d.id = c.doc GROUP BY d.lang ORDER BY 2, 1 LIMIT 3;
-- process
SELECT kind, round(min(vec_distance_l2(v, '[3,4,5,1]')), 4) AS m FROM c GROUP BY kind ORDER BY m, kind LIMIT 3;
-- process: rows without a partner by a condition with the row of a query around it
SELECT d.id, (SELECT c.id FROM c LEFT JOIN d AS x ON x.id = c.doc AND x.id > (SELECT d.id) * 7 WHERE x.id IS NULL ORDER BY c.id LIMIT 1) FROM d WHERE d.id < 4;
-- process
SELECT d.id, (SELECT count(*) FROM c LEFT JOIN d AS x ON x.id = c.doc AND x.id > d.id * 1000 WHERE x.id IS NULL) FROM d WHERE d.id < 4;
-- process: what the transaction changed, where a subquery reads all of the table before
BEGIN;
DELETE FROM d WHERE id > 4000;
INSERT INTO d(lang, title) VALUES ('xx', 'new');
SELECT * FROM d WHERE id >= (SELECT max(rowid) - 1 FROM d) ORDER BY id LIMIT 5;
SELECT count(*), max(id) FROM d WHERE id >= (SELECT max(id) - 0 FROM d);
SELECT count(*) FROM d JOIN c ON c.doc = d.id WHERE d.id >= (SELECT max(id) - 1 FROM d);
ROLLBACK;
