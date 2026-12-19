-- ORDER BY inside aggregate calls (SQLite 3.44+): inputs fed in key order; DISTINCT keeps the first row of a value in input order before sorting; string_agg(x, sep); scalar and window calls refuse ORDER BY
CREATE TABLE t(a, b); INSERT INTO t VALUES (1, 'x'), (2, 'y'), (3, 'x'), (NULL, 'z'), (2, NULL);
SELECT group_concat(a ORDER BY b DESC, a), group_concat(DISTINCT b ORDER BY a DESC), string_agg(a, '-' ORDER BY a DESC) FROM t;
SELECT b, group_concat(a ORDER BY a DESC NULLS FIRST) FROM t GROUP BY b ORDER BY 1;
SELECT group_concat(a, b ORDER BY b NULLS LAST), group_concat(b, '' ORDER BY rowid DESC) FROM t;
SELECT count(a ORDER BY b), count(DISTINCT a ORDER BY b), min(a ORDER BY b), max(a ORDER BY b), avg(a ORDER BY b), total(a ORDER BY b), sum(a ORDER BY -a) FROM t;
SELECT b, (SELECT group_concat(x.a ORDER BY t.a - x.a) FROM t x) FROM t ORDER BY 1;
SELECT group_concat(a ORDER BY (SELECT 1)) FROM t WHERE a > 5;
SELECT abs(1 ORDER BY 2);
SELECT group_concat(b ORDER BY a) OVER () FROM t;
SELECT string_agg(a) FROM t;
