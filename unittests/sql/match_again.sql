-- Subqueries on keyword tables that run once per row, joined: what a MATCH knows is that run's
CREATE TABLE docs(id INTEGER PRIMARY KEY, title TEXT, body TEXT, cat INT);
INSERT INTO docs VALUES (1, 'moon', 'stone river moon', 1), (2, 'sun', 'river delta sun sun', 2), (3, 'river', 'alpha beta', 1), (4, 'stone', 'moon moon river', 3), (5, 'delta', 'sun and moon', 2), (6, 'beta', 'river river river stone', 1);
CREATE VIRTUAL TABLE f USING fts5(title, body);
INSERT INTO f(rowid, title, body) SELECT id, title, body FROM docs;
CREATE TABLE qs(id INTEGER PRIMARY KEY, q TEXT, c INT);
INSERT INTO qs VALUES (1, 'moon', 1), (2, 'river stone', 1), (3, 'sun OR delta', 2), (4, '"moon river"', 3), (5, 'none', 1), (6, 'riv*', 2), (7, 'moon', 2);
SELECT qs.id, (SELECT d.id || ' ' || round(rank, 6) FROM f JOIN docs d ON d.id = f.rowid WHERE f MATCH qs.q ORDER BY rank LIMIT 1) FROM qs;
SELECT qs.id, (SELECT group_concat(d.title) FROM docs d JOIN f ON d.id = f.rowid WHERE f MATCH qs.q AND d.cat = qs.c) FROM qs;
SELECT qs.id, (SELECT highlight(f, 1, '<', '>') FROM docs d JOIN f ON d.id = f.rowid WHERE f MATCH qs.q AND d.cat <> qs.c ORDER BY bm25(f, 2.0, 1.0), d.id LIMIT 1) FROM qs;
SELECT qs.id, (SELECT count(*) FROM docs d JOIN f ON d.id = f.rowid WHERE f MATCH 'river AND stone' AND d.id > qs.id) FROM qs;
SELECT qs.id FROM qs WHERE EXISTS (SELECT 1 FROM docs d JOIN f ON d.id = f.rowid WHERE f MATCH qs.q AND rank < -0.6 AND d.cat = qs.c);
SELECT qs.id, (SELECT max(n) FROM (SELECT d.cat, count(*) AS n FROM docs d JOIN f ON d.id = f.rowid WHERE f MATCH qs.q GROUP BY d.cat)) FROM qs;
SELECT qs.id, (SELECT count(*) FROM (SELECT d.id FROM docs d JOIN f ON d.id = f.rowid WHERE f MATCH qs.q UNION SELECT rowid FROM f WHERE f MATCH 'title : moon')) FROM qs;
SELECT qs.id, (SELECT count(f.rowid) FROM docs d LEFT JOIN f ON f.rowid = d.id AND f MATCH qs.q WHERE d.cat = 1) FROM qs;
SELECT qs.id, (SELECT group_concat(a.rowid || b.rowid) FROM f a JOIN f b ON b.rowid = a.rowid + 1 WHERE a.f MATCH qs.q AND b.f MATCH 'river') FROM qs;
INSERT INTO qs VALUES (8, '"broken', 1);
SELECT qs.id, (SELECT count(*) FROM docs d JOIN f ON d.id = f.rowid WHERE f MATCH qs.q) FROM qs;
