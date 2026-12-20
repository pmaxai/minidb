-- GROUP BY and ORDER BY terms that are integers name result columns as in
-- SQLite (sqlite3ExprIsInteger): integer literals that fit 32 bits, also
-- under unary + and -; out of range is an error, an aggregate column is a
-- GROUP BY error; larger integers, reals, TRUE/FALSE and strings are
-- constants (no error, no order); compounds too.
CREATE TABLE t (a INTEGER, b TEXT);
INSERT INTO t VALUES (2, 'x'), (1, 'y'), (2, 'z'), (3, 'x');
SELECT a, count(*) FROM t GROUP BY 1;
SELECT b, count(*) FROM t GROUP BY 1 ORDER BY 1;
SELECT b, a FROM t GROUP BY 1, 2 ORDER BY 2, +1;
SELECT a % 2 AS k, count(*) FROM t GROUP BY k ORDER BY 1;
SELECT a, count(*) FROM t GROUP BY 2;
SELECT a, count(*) FROM t GROUP BY 3;
SELECT a, count(*) FROM t GROUP BY 0;
SELECT a, count(*) FROM t GROUP BY 2147483648;
SELECT a FROM t ORDER BY -1;
SELECT a FROM t ORDER BY 2147483647;
SELECT a FROM t ORDER BY 2147483648, 1;
SELECT a FROM t ORDER BY 9223372036854775807, 1 DESC;
SELECT a FROM t ORDER BY 0x100000000, 1;
SELECT a FROM t ORDER BY TRUE, 1;
SELECT a FROM t ORDER BY +1;
SELECT a FROM t ORDER BY 1.0, -(1) * 0 + 1;
SELECT a FROM t UNION SELECT 5 ORDER BY 1 DESC;
SELECT a FROM t UNION SELECT 5 ORDER BY 2;
SELECT a FROM t UNION SELECT 5 ORDER BY 2147483648;
