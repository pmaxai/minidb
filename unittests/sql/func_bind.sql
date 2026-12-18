-- Function name and argument count are checked when the statement is
-- bound, so errors come even when no row is evaluated (as SQLite).
CREATE TABLE t(a);
SELECT nosuch(a) FROM t;
SELECT round(1, 2, 3) FROM t;
SELECT abs(*) FROM t;
SELECT a FROM t WHERE upper(a, 1);
SELECT count(*), sum(a), max(a), min(a, 1) FROM t;
UPDATE t SET a = nosuch(1) WHERE 0;
DELETE FROM t WHERE length();
