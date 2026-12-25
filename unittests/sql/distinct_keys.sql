-- DISTINCT that changes nothing (alike.c), and what looks as if it were so.
CREATE TABLE a(id INTEGER PRIMARY KEY, b INT, t TEXT UNIQUE, n TEXT COLLATE NOCASE NOT NULL UNIQUE, x INT);
CREATE TABLE b(id INTEGER PRIMARY KEY, a INT, k TEXT NOT NULL UNIQUE, c INT NOT NULL, d INT NOT NULL, UNIQUE(c, d));
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 5000) INSERT INTO a SELECT i, i % 300, CASE WHEN i % 7 THEN 't' || i END, 'n' || i, i % 10 FROM s;
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 300) INSERT INTO b SELECT i, i * 3 % 100, CASE WHEN i % 2 THEN i || '' ELSE '0' || (i - 1) END, i % 30, i / 30 FROM s;
SELECT count(*) FROM (SELECT DISTINCT id, x FROM a);
SELECT count(*) FROM (SELECT DISTINCT t FROM a);
SELECT count(*) FROM (SELECT DISTINCT n FROM a);
SELECT count(*) FROM (SELECT DISTINCT n COLLATE BINARY FROM a);
SELECT count(*) FROM (SELECT DISTINCT substr(t, 1, 2) FROM a WHERE t IS NOT NULL);
SELECT count(*) FROM (SELECT DISTINCT a.id, b.c FROM a JOIN b ON b.id = a.b);
SELECT count(*) FROM (SELECT DISTINCT a.id, b.c FROM a LEFT JOIN b ON b.id = a.b);
SELECT count(*) FROM (SELECT DISTINCT a.b, b.c FROM a JOIN b ON b.id = a.b);
-- the ON of a LEFT JOIN finds no row of what stands before it
SELECT count(*) FROM (SELECT DISTINCT b.id FROM a LEFT JOIN b ON a.id = b.a);
SELECT count(*) FROM (SELECT DISTINCT b.id, a.id FROM b LEFT JOIN a ON a.id = b.a AND a.x = 3);
-- a number is equal to more than one text
SELECT count(*) FROM (SELECT DISTINCT a.id FROM a JOIN b ON b.k = a.id);
SELECT count(*) FROM (SELECT DISTINCT a.id FROM a JOIN b ON b.k = a.id || '');
-- texts that are equal under the comparison's collation
SELECT count(*) FROM (SELECT DISTINCT a.x FROM a JOIN b ON a.t = 't' || b.id COLLATE NOCASE);
INSERT INTO a VALUES (5001, 1, 'T8', 't8', 1);
INSERT INTO b VALUES (301, 1, 't8', 31, 1), (302, 1, 'T8', 31, 2);
SELECT DISTINCT a.id FROM a JOIN b ON a.n = b.k;
SELECT DISTINCT a.id FROM a JOIN b ON b.k = a.n;
-- a key of two columns: one shows, one is looked up
SELECT count(*) FROM (SELECT DISTINCT b.c, a.id FROM a JOIN b ON b.d = a.x);
SELECT count(*) FROM (SELECT DISTINCT b.c FROM a JOIN b ON b.d = a.x);
SELECT count(*) FROM (SELECT DISTINCT b.c, b.d, a.id FROM a JOIN b ON b.a = a.id);
SELECT DISTINCT a.id, b.d FROM a JOIN b ON b.id = a.b ORDER BY b.d DESC, a.id LIMIT 3;
SELECT DISTINCT b.d, a.x FROM a JOIN b ON b.id = a.b ORDER BY b.d, a.x DESC LIMIT 4 OFFSET 2;
SELECT DISTINCT a.x, b.c FROM a JOIN b ON b.id = a.b WHERE a.b IN (SELECT id FROM b WHERE c = 7) ORDER BY a.x, b.c;
SELECT a.x, count(*), max(b.k) FROM a JOIN b ON b.id = a.b GROUP BY a.x ORDER BY a.x LIMIT 3;
SELECT a.n, count(*) FROM a LEFT JOIN b ON b.c = a.x GROUP BY a.n ORDER BY a.n LIMIT 3;
-- conditions on sets, tested as early as a row of their table is there
SELECT a.id, b.k FROM a LEFT JOIN b ON b.id = a.b WHERE a.b IN (SELECT id FROM b WHERE k = '7') ORDER BY a.x DESC, a.id LIMIT 4;
SELECT count(*), sum(b.d) FROM a JOIN b ON b.id = a.b WHERE a.b IN (SELECT id FROM b WHERE c = 7) AND b.d < 5;
SELECT count(*) FROM a JOIN b ON b.id = a.b WHERE a.b NOT IN (SELECT a FROM b WHERE c < 7);
SELECT count(*) FROM a LEFT JOIN b ON b.id = a.b WHERE a.b IN (SELECT id FROM b WHERE b.c = a.x);
