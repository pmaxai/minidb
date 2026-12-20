-- A name inside an ORDER BY expression that is no column of the FROM
-- tables names a result alias (SQLite), also over groups, windows and
-- DISTINCT; a real column of that name still wins.
CREATE TABLE g (a INT, b INT);
INSERT INTO g VALUES (1, 10), (2, 20), (3, 5);
SELECT a + 1 AS y FROM g WHERE y > 2;
SELECT a + 1 AS y FROM g ORDER BY y * -1;
SELECT a AS b FROM g ORDER BY b;
SELECT a AS b FROM g ORDER BY b + 0;
SELECT a % 2 AS k, sum(b) AS s FROM g GROUP BY k HAVING s * 2 > 20;
SELECT a % 2 AS k, sum(b) AS s FROM g GROUP BY k ORDER BY s + 0;
SELECT a % 2 AS k, sum(b) AS s FROM g GROUP BY k ORDER BY -s;
SELECT a AS z FROM g GROUP BY z ORDER BY -z;
SELECT a AS z, row_number() OVER (ORDER BY a) AS rn FROM g ORDER BY rn * -1;
SELECT DISTINCT a % 2 AS m FROM g ORDER BY m * -1;
SELECT a AS q FROM g ORDER BY (SELECT q);
