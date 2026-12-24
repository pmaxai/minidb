-- FULL and RIGHT JOINs whose rows without a left side WHERE drops are LEFT and inner joins (joinplan.c access_drop_right)
CREATE TABLE a(id INTEGER PRIMARY KEY, x INT);
CREATE TABLE b(id INTEGER PRIMARY KEY, x INT);
CREATE TABLE c(id INTEGER PRIMARY KEY, x INT);
INSERT INTO a VALUES (1, 1), (2, 2), (3, NULL), (4, 9);
INSERT INTO b VALUES (1, 2), (2, 5), (3, NULL), (4, 9);
INSERT INTO c SELECT value, value % 5 FROM generate_series(1, 1000);
EXPLAIN QUERY PLAN SELECT * FROM a FULL JOIN b ON b.x = a.x WHERE a.x > 1;
SELECT a.id, b.id FROM a FULL JOIN b ON b.x = a.x WHERE a.x > 1 ORDER BY 1, 2;
SELECT a.id, b.id FROM a FULL JOIN b ON b.x = a.x WHERE b.x > 1 ORDER BY 1, 2;
SELECT a.id, b.id FROM a FULL JOIN b ON b.x = a.x WHERE b.x > 1 AND a.x > 1 ORDER BY 1, 2;
SELECT a.id, b.id FROM a FULL JOIN b ON b.x = a.x WHERE a.x IS NULL ORDER BY 1, 2;
SELECT a.id, b.id FROM a RIGHT JOIN b ON b.x = a.x WHERE a.x > 1 OR b.id = 2 ORDER BY 1, 2;
SELECT a.id, b.id FROM a RIGHT JOIN b ON b.x = a.x WHERE a.x NOT IN (7) ORDER BY 1, 2;
SELECT a.id, b.id FROM a LEFT JOIN b ON b.x = a.x FULL JOIN c ON c.id = b.id WHERE c.id < 4 AND coalesce(a.x, 0) = 0 ORDER BY 1, 2;
-- a million rows of the join looked at, or few
SELECT count(*) FROM a, c c1, c c2 FULL JOIN b ON b.x > c2.x WHERE a.id = 2 AND c1.id = a.x AND c2.id = 7;
SELECT count(*) FROM c c1 JOIN c c2 JOIN b ON c1.id IN (SELECT x FROM b WHERE id > 9) AND c2.x >= 0;
SELECT count(*) FROM c c1 JOIN c c2 JOIN b ON c1.id IN (SELECT x FROM b WHERE x = c1.x) AND c2.x = 1;
SELECT count(*) FROM b LEFT JOIN a ON b.x > a.id AND b.x <= a.id + 2 JOIN c c1 ON c1.x >= 0 OR a.x > b.x, c WHERE a.x = 'none';
