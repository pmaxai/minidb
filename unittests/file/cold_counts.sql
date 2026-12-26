-- How many rows an index in the file has for conditions on three of its
-- columns, or on the rowid behind them
CREATE TABLE p (id INTEGER PRIMARY KEY, a INT, b INT, c INT, d TEXT);
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 9000) INSERT INTO p SELECT v, v % 10, v % 7, v % 3, 'some text ' || v FROM n;
CREATE INDEX pabc ON p (a, b, c);
CREATE INDEX pb ON p (b);
-- process
SELECT count(*) FROM p WHERE a = 1 AND b = 2 AND c = 1;
-- process
SELECT count(*) FROM p WHERE a = 1 AND b = 2 AND c > 1;
-- process
SELECT count(*) FROM p WHERE a = 1 AND b = 2 AND id > 4000;
-- process
SELECT count(*) FROM p WHERE b = 2 AND id > 8000;
-- process
SELECT count(*) FROM p WHERE b = 2;
-- process
SELECT id FROM p WHERE b = 3 AND id > 7000 ORDER BY id LIMIT 3;
-- process
SELECT id, c FROM p WHERE a = 1 AND b = 2 AND c = 1 ORDER BY id DESC LIMIT 2;
-- process
SELECT (SELECT count(*) FROM p WHERE p.b = q.v AND p.id > 8000) FROM (SELECT 1 AS v UNION ALL SELECT 2 UNION ALL SELECT 9) q;
