-- a range follows from a row comparison as in SQLite: only if the other side reads no column
CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b INT, e TEXT, h TEXT);
CREATE INDEX ia ON t(a);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 1000) INSERT INTO t SELECT i, i*7919%60-20, i%50, CASE i%3 WHEN 0 THEN 'x' WHEN 1 THEN 'longer than eight' ELSE 'y' END, CASE i%2 WHEN 0 THEN 'x' ELSE 'y' END FROM g;
SELECT id, a, e FROM t WHERE e = 'longer than eight' AND (a, e) < (-15, h);
SELECT id, a, e FROM t WHERE (a, e) < (-15, h);
SELECT id, a, e FROM t WHERE (a, e) > (35.5, h) AND e LIKE '%e%';
SELECT id, a, e FROM t WHERE (a, e) >= (35, h) AND b < 9;
SELECT id, a, e FROM t WHERE (a, e) < (-15.5, h) AND (e = 'longer than eight') < b AND e = 'longer than eight' AND e LIKE '%e%';
SELECT id, a, e FROM t WHERE (e = 'longer than eight') < b AND e = 'longer than eight' AND (a, e) < (2.5, h) AND e LIKE '%e%';
SELECT id, a, e FROM t WHERE e = 'longer than eight' AND (a, e) < (2.5, h) ;
SELECT id, a, e FROM t WHERE  (a, e) < (2.5, h);
SELECT id, a, e FROM t WHERE (a, e) < (-15, 'x') AND b < 20;
SELECT id, a, e FROM t WHERE (abs(-35), 'x') < (a, e) AND b < 20;
SELECT id, a FROM t WHERE (a, id) > (2 + 34, abs(-900)) ;
SELECT id, a FROM t WHERE (a, id) > (36, (SELECT 900)) ;
