-- total() and avg() of a UNION ALL view whose parts have sums beyond 64 bits
CREATE TABLE t(id INTEGER PRIMARY KEY, k INT, big INT, s TEXT);
WITH RECURSIVE g(value) AS (SELECT 1 UNION ALL SELECT value+1 FROM g WHERE value<200) INSERT INTO t SELECT value, value % 7, 9000000000000000000 - value * 3, 's' || value FROM g;
WITH RECURSIVE g(value) AS (SELECT 1 UNION ALL SELECT value+1 FROM g WHERE value<200) INSERT INTO t SELECT value + 200, value % 7, value * 5, 's' || value FROM g;
CREATE VIEW v AS SELECT * FROM t WHERE id % 2 = 0 UNION ALL SELECT * FROM t WHERE id % 2 = 1;
SELECT total(big) FROM v;
SELECT avg(big), count(*) FROM v;
SELECT total(big), avg(big), max(big) FROM v WHERE id < 3;
SELECT sum(big), total(big) FROM v WHERE id > 200;
SELECT sum(big), total(big) FROM v WHERE id < 3;
SELECT total(big) + 1, sum(k) FROM v WHERE id < 30;
SELECT total(big) FROM v WHERE id = 2;
SELECT total(big) FROM v WHERE id < 0;
SELECT k, total(big), avg(big) FROM v GROUP BY k ORDER BY k;
SELECT total(big) FROM (SELECT big FROM t UNION ALL SELECT big FROM t);
SELECT sum(big) FROM (SELECT big FROM t UNION ALL SELECT big FROM t);
