-- sum/total/avg as SQLite 3.43+: integer sum until a non-integer or an
-- overflow, then Kahan-Babuska-Neumaier (results equal to sqlite3).
CREATE TABLE t (x REAL);
INSERT INTO t VALUES (0.1),(0.1),(0.1),(0.1),(0.1),(0.1),(0.1),(0.1),(0.1),(0.1);
SELECT sum(x), sum(x) = 1.0, avg(x), total(x), CAST(sum(x) AS TEXT) FROM t;
SELECT sum(x) FROM (SELECT 1e100 AS x UNION ALL SELECT 1.0 UNION ALL SELECT -1e100);
SELECT sum(x), total(x), avg(x) FROM (SELECT 9223372036854775807 AS x UNION ALL SELECT 1);
SELECT sum(x), total(x), avg(x) FROM (SELECT 9223372036854775807 AS x UNION ALL SELECT 1 UNION ALL SELECT 0.5);
SELECT sum(x), total(x), avg(x) FROM (SELECT 9223372036854775807 AS x UNION ALL SELECT 0.5 UNION ALL SELECT 1);
SELECT sum(x), total(x), avg(x) FROM (SELECT '3' AS x UNION ALL SELECT '7x' UNION ALL SELECT 'a' UNION ALL SELECT x'31');
SELECT sum(x), avg(x) FROM (SELECT 1e308 AS x UNION ALL SELECT 1e308 UNION ALL SELECT -1e308);
SELECT sum(x), avg(x), total(x) FROM (SELECT 4503599627370497 AS x UNION ALL SELECT 0.25 UNION ALL SELECT 4503599627370497);
