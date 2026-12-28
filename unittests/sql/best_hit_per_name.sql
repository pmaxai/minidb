CREATE TABLE d (id INTEGER PRIMARY KEY, name TEXT, ten INT);
WITH RECURSIVE n(i) AS (VALUES (1) UNION ALL SELECT i + 1 FROM n WHERE i < 300) INSERT INTO d SELECT i, 'n' || (i % 7), i % 5 FROM n;
CREATE TABLE c (id INTEGER PRIMARY KEY, doc INT, body TEXT);
WITH RECURSIVE n(i) AS (VALUES (1) UNION ALL SELECT i + 1 FROM n WHERE i < 12000) INSERT INTO c SELECT i, 1 + i * i % 299, CASE WHEN i % 5 < 3 THEN 'copper ' ELSE 'tin ' END || CASE WHEN i % 7 < 3 THEN 'signal' ELSE 'lamp' END || substr(' of the port and the harbor', 1, i % 27) FROM n;
CREATE VIRTUAL TABLE f USING fts5(body);
INSERT INTO f(rowid, body) SELECT id, body FROM c;
-- the best hit per document's name: the keyword search has as many rows as the table of its texts
SELECT d.name, min(bm25(f)) AS a FROM f, c JOIN d ON d.id = c.doc WHERE f MATCH 'copper signal' AND c.id = f.rowid AND d.ten = 2 GROUP BY d.name ORDER BY round(a, 9), 1 LIMIT 5;
SELECT d.name, round(min(rank), 6) AS a FROM f, c JOIN d ON d.id = c.doc WHERE f MATCH 'copper' AND c.id = f.rowid AND d.ten = 2 GROUP BY d.name ORDER BY a, 1 LIMIT 3;
