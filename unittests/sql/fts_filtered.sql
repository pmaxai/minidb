-- keyword searches with further conditions, and by texts of another table (tested against SQLite)
CREATE TABLE docs(id INTEGER PRIMARY KEY, title TEXT, body TEXT, cat INT);
WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 3000)
INSERT INTO docs SELECT i, CASE i % 7 WHEN 0 THEN 'alpha' WHEN 1 THEN 'beta alpha' ELSE 'moon' END, 'river ' || (i % 13) || ' stone x' || i || CASE WHEN i % 5 = 0 THEN ' alpha alpha' ELSE '' END, i % 4 FROM c;
CREATE VIRTUAL TABLE f USING fts5(title, body);
INSERT INTO f(rowid, title, body) SELECT id, title, body FROM docs;
-- the best rows first, then the other conditions
SELECT rowid, round(rank, 6) FROM f WHERE f MATCH 'alpha' AND rowid > 8 ORDER BY rank, rowid LIMIT 3;
SELECT rowid, snippet(f, 1, '[', ']', '..', 3) FROM f WHERE f MATCH 'alpha' AND title <> 'moon' ORDER BY bm25(f), rowid LIMIT 3;
SELECT rowid FROM f WHERE f MATCH 'alpha' AND rowid IN (SELECT id FROM docs WHERE cat = 2) ORDER BY rank, rowid LIMIT 4;
SELECT rowid FROM f WHERE f MATCH 'alpha' AND rowid IN (35, 7, 9, 2100, 40, 4000) ORDER BY rank, rowid LIMIT 4;
SELECT rowid FROM f WHERE f MATCH 'river' AND rowid BETWEEN 2990 AND 2994 ORDER BY rank DESC, rowid LIMIT 4;
SELECT rowid FROM f WHERE f MATCH 'alpha' AND title = 'no such' ORDER BY rank LIMIT 4;
SELECT rowid FROM f WHERE f MATCH 'alpha' AND rowid > 5000 ORDER BY rank LIMIT 4;
SELECT rowid, -rank > 0 FROM f WHERE f MATCH 'alpha' AND rowid % 2 = 1 ORDER BY -rank DESC, rowid LIMIT 2;
EXPLAIN SELECT rowid FROM f WHERE f MATCH 'alpha' AND rowid > 8 ORDER BY rank LIMIT 3;
-- nothing but the number of them
SELECT count(*) FROM f WHERE f MATCH 'alpha';
SELECT count(*), count(*) + 1, min(rowid) FROM f WHERE f MATCH 'alpha NOT beta';
SELECT count(*), title FROM f WHERE f MATCH 'beta';
SELECT count(*) FROM f WHERE f MATCH '"stone x17"';
SELECT count(*) FROM f WHERE title MATCH 'alpha NOT stone';
SELECT count(*) FROM f WHERE f MATCH 'nothing';
-- texts to search for from another table
CREATE TABLE qs(id INTEGER PRIMARY KEY, q TEXT);
INSERT INTO qs(q) VALUES ('alpha'), ('beta NOT 5'), ('x17'), ('x3*'), ('"river 5"'), ('nothing'), ('x17');
EXPLAIN SELECT qs.id, f.rowid FROM f JOIN qs ON f MATCH qs.q;
SELECT qs.id, count(*), min(f.rowid) FROM f JOIN qs ON f MATCH qs.q GROUP BY qs.id;
SELECT qs.id, count(*) FROM qs, f(qs.q) GROUP BY qs.id;
SELECT qs.id, f.rowid, round(f.rank, 6), bm25(f) IS NULL, highlight(f, 0, '<', '>') FROM qs LEFT JOIN f ON f MATCH qs.q WHERE qs.id IN (3, 6) ORDER BY 1, 2;
SELECT qs.id, f.rowid, d.cat FROM qs JOIN f ON f MATCH qs.q JOIN docs d ON d.id = f.rowid WHERE d.cat = 1 ORDER BY f.rank, qs.id, f.rowid LIMIT 4;
SELECT qs.id, (SELECT group_concat(rowid) FROM (SELECT f.rowid FROM f WHERE f MATCH qs.q ORDER BY rank, rowid LIMIT 3)) FROM qs;
UPDATE f SET title = 'beta' WHERE rowid = 17;
SELECT qs.id, count(*) FROM qs, f(qs.q) WHERE qs.id < 4 GROUP BY qs.id;
INSERT INTO qs(q) VALUES ('a AND');
SELECT count(*) FROM qs JOIN f ON f MATCH qs.q;
