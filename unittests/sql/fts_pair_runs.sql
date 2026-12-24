-- Phrases of two words read the pairs of neighbouring words, which are kept
-- as sorted runs per range of rows (fts_pairs.c): 20,000 rows a statement
-- make small runs, the third statement a large one in their place; then a
-- few rows in runs change, rows come after the runs (too few for a run, then
-- enough for small ones), and many rows go (the index is packed and the
-- pairs are found again when phrases ask). Answers as SQLite's fts5.
CREATE VIRTUAL TABLE f USING fts5(body);
WITH RECURSIVE s(n) AS (SELECT 1 UNION ALL SELECT n + 1 FROM s WHERE n < 20000)
INSERT INTO f (rowid, body) SELECT n, 'a' || (n % 7) || ' b' || (n % 11) || ' a' || (n * 7 % 13) || ' c' || (n % 5) FROM s;
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a3 b4"';
WITH RECURSIVE s(n) AS (SELECT 20001 UNION ALL SELECT n + 1 FROM s WHERE n < 40000)
INSERT INTO f (rowid, body) SELECT n, 'a' || (n % 7) || ' b' || (n % 11) || ' a' || (n * 7 % 13) || ' c' || (n % 5) FROM s;
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a3 b4"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b4 a5"';
WITH RECURSIVE s(n) AS (SELECT 40001 UNION ALL SELECT n + 1 FROM s WHERE n < 60000)
INSERT INTO f (rowid, body) SELECT n, 'a' || (n % 7) || ' b' || (n % 11) || ' a' || (n * 7 % 13) || ' c' || (n % 5) FROM s;
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a3 b4"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b4 a5"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a12 c2"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"c2 a1"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b1 a2 c3"';
SELECT rowid, round(bm25(f), 5) FROM f WHERE f MATCH '"a6 b10"' ORDER BY rank, rowid LIMIT 4;
-- rows in runs change: a pair they never had, one they lose, one twice in a row
UPDATE f SET body = 'c2 a1 a3 b4 a3 b4' WHERE rowid % 9973 = 5;
UPDATE f SET body = 'b4 a3' WHERE rowid IN (3, 10, 59999);
DELETE FROM f WHERE rowid BETWEEN 100 AND 110;
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a3 b4"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"c2 a1"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b4 a3"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a1 a3"';
SELECT rowid, round(bm25(f), 5) FROM f WHERE f MATCH '"a3 b4"' ORDER BY rank, rowid LIMIT 4;
-- rows after the runs: pairs that have a list by now and pairs that have none
INSERT INTO f (rowid, body) VALUES (70001, 'a3 b4 x1'), (70002, 'b4 a3 b4 a5'), (70003, 'x1 x2'), (70004, 'a0 b0 a0 c0');
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a3 b4"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b4 a5"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"x1 x2"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a0 b0"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b0 a0 c0"';
UPDATE f SET body = 'x1 x2 x1 x2' WHERE rowid = 70004;
DELETE FROM f WHERE rowid = 70003;
SELECT rowid, round(bm25(f), 5) FROM f WHERE f MATCH '"x1 x2"' ORDER BY rank, rowid;
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a0 b0"';
-- more rows, statement by statement, with phrases in between
WITH RECURSIVE s(n) AS (SELECT 80001 UNION ALL SELECT n + 1 FROM s WHERE n < 81000)
INSERT INTO f (rowid, body) SELECT n, 'a' || (n % 7) || ' b' || (n % 11) || ' x' || (n % 3) FROM s;
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b4 x1"';
WITH RECURSIVE s(n) AS (SELECT 81001 UNION ALL SELECT n + 1 FROM s WHERE n < 82000)
INSERT INTO f (rowid, body) SELECT n, 'a' || (n % 7) || ' b' || (n % 11) || ' x' || (n % 3) FROM s;
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b4 x1"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a3 b4"';
-- many rows go at once
DELETE FROM f WHERE rowid % 3 = 0;
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a3 b4"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b4 x1"';
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"b4 a5"';
INSERT INTO f (rowid, body) VALUES (90001, 'a3 b4'), (90002, 'b4 x1 a3 b4');
SELECT count(*), sum(rowid) FROM f WHERE f MATCH '"a3 b4"';
SELECT rowid, round(bm25(f), 5) FROM f WHERE f MATCH '"b4 x1"' ORDER BY rank, rowid LIMIT 3;
