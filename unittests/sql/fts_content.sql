-- an fts5 table with external content, kept in step by triggers
CREATE TABLE docs(id INTEGER PRIMARY KEY, title TEXT, body TEXT, n INT);
INSERT INTO docs VALUES (1, 'a', 'hello world', 5), (2, 'b', 'bye moon', 6);
CREATE VIRTUAL TABLE docs_fts USING fts5(title, body, content='docs', content_rowid='id');
INSERT INTO docs_fts(docs_fts) VALUES ('rebuild');
CREATE TRIGGER docs_ai AFTER INSERT ON docs BEGIN
  INSERT INTO docs_fts(rowid, title, body) VALUES (new.id, new.title, new.body);
END;
CREATE TRIGGER docs_ad AFTER DELETE ON docs BEGIN
  INSERT INTO docs_fts(docs_fts, rowid, title, body) VALUES ('delete', old.id, old.title, old.body);
END;
CREATE TRIGGER docs_au AFTER UPDATE ON docs BEGIN
  INSERT INTO docs_fts(docs_fts, rowid, title, body) VALUES ('delete', old.id, old.title, old.body);
  INSERT INTO docs_fts(rowid, title, body) VALUES (new.id, new.title, new.body);
END;
SELECT d.id, d.title, bm25(docs_fts), snippet(docs_fts, 1, '[', ']', '…', 5) FROM docs_fts JOIN docs d ON d.id = docs_fts.rowid WHERE docs_fts MATCH 'hello' ORDER BY rank;
UPDATE docs SET body = 'hello sun', id = 7 WHERE id = 2;
INSERT INTO docs(title, body) VALUES ('c', 'hello sun and moon'), ('d', 'nothing');
DELETE FROM docs WHERE id = 1;
SELECT rowid, title, highlight(docs_fts, 1, '<', '>') FROM docs_fts WHERE docs_fts MATCH 'hello' ORDER BY rowid;
SELECT rowid, * FROM docs_fts;
SELECT * FROM docs;
INSERT INTO docs_fts(docs_fts) VALUES ('delete-all');
SELECT count(*) FROM docs_fts WHERE docs_fts MATCH 'hello';
INSERT INTO docs_fts(docs_fts) VALUES ('rebuild');
SELECT rowid FROM docs_fts WHERE docs_fts MATCH 'hello sun';
CREATE VIRTUAL TABLE own USING fts5(x);
INSERT INTO own(own, rowid, x) VALUES ('delete', 1, 'q');
INSERT INTO own(own) VALUES ('delete-all');
INSERT INTO own(own) VALUES ('rebuild');
CREATE VIRTUAL TABLE bad USING fts5(x, content='docs');
INSERT INTO bad(bad) VALUES ('rebuild');
CREATE VIRTUAL TABLE none USING fts5(x, content='');
INSERT INTO none(none) VALUES ('rebuild');
SELECT name, sql FROM sqlite_schema WHERE name = 'docs_fts';
-- commands from a query, and rows without one
CREATE TABLE book(id INTEGER PRIMARY KEY, a TEXT, b TEXT);
CREATE VIRTUAL TABLE bf USING fts5(a, b, content='book', content_rowid='id');
INSERT INTO book VALUES (1, 'one apple', 'red'), (2, 'two apples', 'green'), (3, 'three pears', 'yellow'), (7, 'plain row', 'x');
INSERT INTO bf(rowid, a, b) SELECT * FROM book WHERE id < 5;
INSERT INTO bf(bf, rowid, a, b) SELECT 'delete', id, a, b FROM book WHERE id IN (1, 3);
SELECT rowid FROM bf WHERE bf MATCH 'apple OR apples OR pears' ORDER BY rowid;
INSERT INTO bf(bf, rowid, a, b) VALUES (NULL, 7, 'plain row', 'x'), ('delete', 2, 'two apples', 'green');
SELECT rowid, a FROM bf WHERE bf MATCH 'plain OR apples' ORDER BY rowid;
INSERT INTO bf(bf) SELECT 'rebuild';
INSERT INTO bf(bf, rowid, a, b) SELECT 'delete', id, a, b FROM book WHERE id > 100;
INSERT INTO bf(bf) SELECT 'nonsense';
SELECT rowid FROM bf WHERE bf MATCH 'apple OR apples OR pears OR plain' ORDER BY rowid;
