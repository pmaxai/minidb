-- WHERE indexed_column = constant alone is not tested per row (the
-- index finds exactly the rows the term is true for): text, numeric and
-- untyped columns, keys converted by affinity, NULL keys (never true),
-- blobs, -0.0, and a correlated subquery's key.
CREATE TABLE t (id INTEGER PRIMARY KEY, g INTEGER, s TEXT, b, n NUMERIC);
CREATE INDEX t_g ON t(g);
CREATE INDEX t_s ON t(s);
CREATE INDEX t_b ON t(b);
CREATE INDEX t_n ON t(n);
INSERT INTO t VALUES (1, 5, 'a', 5, 5), (2, 5.0, 5, '5', '5'), (3, '5', 'A', x'35', 5.5), (4, NULL, NULL, NULL, NULL), (5, 0, '0', 0.0, -0.0), (6, 'abc', 'abc', 'abc', 'abc'), (7, x'01', x'01', x'01', x'01');
SELECT id FROM t WHERE g = 5;
SELECT id FROM t WHERE g = '5';
SELECT id FROM t WHERE g = 'abc';
SELECT id FROM t WHERE g = NULL;
SELECT id FROM t WHERE g = -0.0;
SELECT id FROM t WHERE s = 5;
SELECT id FROM t WHERE s = '5';
SELECT id FROM t WHERE s = 'a';
SELECT id FROM t WHERE b = 5;
SELECT id FROM t WHERE b = '5';
SELECT id FROM t WHERE b = x'35';
SELECT id FROM t WHERE n = 5;
SELECT id FROM t WHERE n = '5.5';
SELECT id FROM t WHERE n = 0;
SELECT id FROM t WHERE g = x'01';
SELECT id, (SELECT count(*) FROM t AS u WHERE u.g = t.id) FROM t ORDER BY id;
