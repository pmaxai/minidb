-- A one-term range WHERE on an indexed numeric column with number bounds
-- is not tested again per row (the index slice is exactly its rows):
-- NULL, text and blob values in the column, upper-only ranges (NULLs in
-- the slice: still tested), lower-only (text and blobs are greater than
-- every number), BETWEEN, strict bounds, reals and integers, the rowid.
CREATE TABLE t (id INTEGER PRIMARY KEY, g INTEGER, v REAL, n NUMERIC);
CREATE INDEX t_g ON t(g);
CREATE INDEX t_v ON t(v);
CREATE INDEX t_n ON t(n);
INSERT INTO t VALUES (1, 5, 1.5, 3), (2, 12, 2.5, 'w1'), (3, x'01', 3.5, '7'), (4, 'w3', 4.5, 12), (5, 9.5, 8, 15), (6, NULL, 9, 2), (7, 10, NULL, NULL), (8, -3, 4.5, 7.0), (9, 9007199254740993, 1e300, '');
SELECT id FROM t WHERE g < 1e1;
SELECT id FROM t WHERE g <= 10;
SELECT id FROM t WHERE g > 5;
SELECT id FROM t WHERE g >= 5;
SELECT id FROM t WHERE 5 < g;
SELECT id FROM t WHERE g BETWEEN 5 AND 12;
SELECT id FROM t WHERE g BETWEEN 9.5 AND 9007199254740992.0;
SELECT id FROM t WHERE g > 9007199254740992;
SELECT count(*), sum(g) FROM t WHERE v BETWEEN 2 AND 9;
SELECT count(*), sum(id) FROM t WHERE v > 4.5;
SELECT id FROM t WHERE n >= 7;
SELECT id FROM t WHERE n BETWEEN '3' AND 12;
SELECT id FROM t WHERE id BETWEEN 2 AND 5.5;
SELECT id FROM t WHERE id < 4;
SELECT id, v FROM t WHERE v > 2 ORDER BY v DESC LIMIT 3;
