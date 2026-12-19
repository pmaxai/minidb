-- Real -> text as SQLite 3.52+: 15 significant digits when they read
-- back as the same double, else 17 (rounded 19 -> 18 -> 17 digits);
-- subnormals always 17. (Not matched: SQLite also uses 17 digits for a
-- few percent of values whose 15 digits do read back, e.g. 8.1904761904761898.)
SELECT CAST(1.0 / 3 AS TEXT), 2.0 / 3 || '', quote(0.1 + 0.7), CAST(0.1 + 0.2 AS TEXT);
SELECT CAST(9223372036854775807.0 AS TEXT), CAST(123456789012345678.0 AS TEXT), CAST(1e100 AS TEXT);
SELECT CAST(0.1 AS TEXT), CAST(47.49 AS TEXT), CAST(1.23 * 2.34 AS TEXT), CAST(100.0 AS TEXT), CAST(-0.0 AS TEXT);
SELECT CAST(5e-324 AS TEXT), CAST(1.7976931348623157e308 AS TEXT), CAST(1e-7 AS TEXT), CAST(1e15 AS TEXT), CAST(1e16 AS TEXT);
SELECT CAST(0.9999999999999999 AS TEXT), CAST(99999999999999.99 AS TEXT);
CREATE TABLE t (a TEXT);
INSERT INTO t VALUES (1.0 / 7), (22 / 7.0), (2.5);
SELECT a, typeof(a), length(a) FROM t;
SELECT group_concat(x, ',') FROM (SELECT 1.0 / 3 AS x UNION ALL SELECT 0.5);
