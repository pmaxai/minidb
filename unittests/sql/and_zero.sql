-- `x AND 0` folds to 0 while parsing, as SQLite (sqlite3ExprAnd): names in x
-- are never resolved; FALSE, 0.0 and other OR/CASE forms still resolve them.
CREATE TABLE t (a);
INSERT INTO t VALUES (1);
SELECT * FROM t WHERE nosuch = 1 AND 0;
SELECT nosuch AND 0 FROM t;
SELECT * FROM t WHERE a = 1 AND 0 AND (SELECT x FROM nosucht);
SELECT nosuch AND false FROM t;
SELECT a AND 0.0, a AND (0), NULL AND 0 FROM t;
