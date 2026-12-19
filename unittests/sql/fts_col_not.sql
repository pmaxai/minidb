-- `col MATCH 'a NOT b'`: NOT tests col only; a row whose other column
-- holds b still matches (the posting narrowing once dropped it).
CREATE VIRTUAL TABLE t USING fts5(x, y);
INSERT INTO t (rowid, x, y) VALUES (1, 'abc d', 'c'), (2, 'abc e', ''), (3, 'abc c', ''), (4, 'zz', 'abc'), (5, 'abc', 'c c');
SELECT rowid FROM t WHERE x MATCH 'abc NOT c' ORDER BY rowid;
SELECT rowid, round(rank, 6) FROM t WHERE x MATCH 'abc NOT c' ORDER BY rank, rowid LIMIT 2;
SELECT rowid FROM t WHERE t MATCH 'abc NOT c' ORDER BY rowid;
SELECT rowid FROM t WHERE t MATCH 'x: abc NOT x: c' ORDER BY rank, rowid LIMIT 5;
