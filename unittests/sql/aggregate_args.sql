-- aggregate argument counts checked when the statement binds (also over no rows), as SQLite: count 0-1 or *, group_concat 1-2, string_agg 2, others 1, DISTINCT exactly 1
CREATE TABLE t(a, b);
SELECT sum(a, b) FROM t;
SELECT sum() FROM t;
SELECT sum(*) FROM t;
SELECT count(a, b) FROM t;
SELECT group_concat(DISTINCT a, b) FROM t;
SELECT count() FROM t;
SELECT group_concat(a, b, a) FROM t;
SELECT string_agg(a) FROM t;
SELECT count(DISTINCT a, b) FROM t;
SELECT avg(a, b) FROM t;
SELECT min(DISTINCT a), count(*), count(a), group_concat(a, '-'), string_agg(a, b) FROM t;
INSERT INTO t VALUES (1, 'x'), (2, 'y');
SELECT total(*) FROM t;
SELECT group_concat() FROM t;
SELECT group_concat(a), string_agg(a, b), count() FROM t;
