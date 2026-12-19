-- posting index (text_index postings): results after changes, in a
-- transaction, and with the same table changed and searched in one statement
CREATE VIRTUAL TABLE d USING fts5(a, b);
INSERT INTO d VALUES ('red apple', 'green'), ('blue sky', 'red'), ('apple pie', NULL), (12, 'apple 12');
SELECT rowid, a FROM d WHERE d MATCH 'apple';
SELECT rowid FROM d WHERE d MATCH '12';
SELECT rowid FROM d WHERE d MATCH 'app*' ORDER BY rowid;
SELECT rowid, round(bm25(d), 6) FROM d WHERE d MATCH 'red OR pie' ORDER BY rank;
UPDATE d SET a = 'plain' WHERE rowid = 1;
SELECT rowid FROM d WHERE d MATCH 'apple';
SELECT rowid FROM d WHERE d MATCH 'red';
DELETE FROM d WHERE d MATCH 'pie';
SELECT rowid FROM d WHERE d MATCH 'apple OR pie';
BEGIN;
INSERT INTO d VALUES ('apple apple', 'x');
SELECT rowid, round(bm25(d), 6) FROM d WHERE d MATCH 'apple' ORDER BY rank;
ROLLBACK;
SELECT rowid, round(bm25(d), 6) FROM d WHERE d MATCH 'apple' ORDER BY rank;
UPDATE d SET b = (SELECT count(*) FROM d WHERE d MATCH 'sky') WHERE d MATCH 'apple OR sky';
SELECT rowid, a, b FROM d ORDER BY rowid;
SELECT rowid FROM d WHERE d MATCH 'nothing';
SELECT rowid FROM d WHERE d MATCH '"blue sky" AND red';
SELECT rowid FROM d WHERE d MATCH 'b: red';
