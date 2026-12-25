-- A column that is an ORDER BY term twice: the second one decides nothing
CREATE TABLE a(id INTEGER PRIMARY KEY, n INT, t TEXT COLLATE NOCASE);
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 40) INSERT INTO a SELECT x, x * 7 % 5, char(65 + x % 3 + 32 * (x % 2)) FROM s;
SELECT id, n FROM a ORDER BY n DESC, n LIMIT 3;
CREATE INDEX a_n ON a(n);
SELECT id, n FROM a ORDER BY n DESC, n LIMIT 3;
SELECT id, n FROM a ORDER BY n, n DESC, id DESC LIMIT 3;
SELECT id, n AS m FROM a ORDER BY 2 DESC, n, m, id LIMIT 3;
SELECT id, t FROM a ORDER BY t, t COLLATE BINARY, t DESC, id LIMIT 9;
SELECT n, count(*) FROM a GROUP BY n ORDER BY count(*), n DESC, n LIMIT 2;
