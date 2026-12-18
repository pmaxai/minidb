-- Bare columns in aggregate queries pick rows as SQLite 3.53 does:
-- the group's first row, or with min()/max() the row where the last
-- min/max aggregate last took a new value (rows of NULLs load until
-- one is non-NULL). Scalar min() takes the later of equal values.
CREATE TABLE u(d, x, y);
INSERT INTO u VALUES (1,5,'a'),(1,9,'b'),(1,9,'c'),(1,2,'d'),(1,2,'e'),(1,NULL,'f'),(2,NULL,'g'),(2,NULL,'h'),(3,7,'i'),(3.0,1,'j');
SELECT d, y, count(*) FROM u GROUP BY d ORDER BY d;
SELECT y, min(x), max(x) FROM u;
SELECT y, max(x), min(x) FROM u;
SELECT y, max(x), sum(x) FROM u;
SELECT y, max(x) FROM u WHERE x IS NULL OR x < 6;
SELECT d, y, max(x) FROM u GROUP BY d ORDER BY d;
SELECT y FROM u GROUP BY d HAVING min(x) > 0 ORDER BY d;
SELECT y, count(*) FROM u WHERE x > 5;
SELECT min(0.0, 0), max(0.0, 0), max(0, 0.0), min(0, 0.0), min(1.0, 1, 1.0), max(1, 1.0, 1);
