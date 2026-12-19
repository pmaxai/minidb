-- `col MATCH q1 AND t MATCH q2` on one fts5 table: bm25, rank and highlight
-- use their AND with the column filter of each side, as SQLite.
CREATE VIRTUAL TABLE f USING fts5(a, b);
INSERT INTO f VALUES ('x y', 'y z'), ('x', 'x y'), ('y y', 'z'), ('z x', 'y');
SELECT rowid, bm25(f) FROM f WHERE a MATCH 'x' AND f MATCH 'y' ORDER BY rowid;
SELECT rowid, bm25(f) FROM f WHERE f MATCH 'y' AND a MATCH 'x' ORDER BY rowid;
SELECT rowid, highlight(f, 0, '[', ']'), highlight(f, 1, '[', ']') FROM f WHERE a MATCH 'x' AND f MATCH 'y' ORDER BY rowid;
SELECT rowid, rank FROM f WHERE b MATCH 'y' AND a MATCH 'x' ORDER BY rowid;
