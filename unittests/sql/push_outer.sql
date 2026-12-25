-- conditions on a compound behind an outer join do not go into its selects
CREATE TABLE a(k INTEGER, t TEXT);
INSERT INTO a VALUES (1,'1'),(2,'x'),(3,NULL);
CREATE VIEW x AS SELECT k AS c, t FROM a UNION ALL SELECT t, k FROM a;
SELECT a.k, x.c FROM a LEFT JOIN x ON x.c = a.t WHERE x.c IS NULL;
SELECT a.k, x.c FROM a LEFT JOIN x ON x.c = a.t WHERE x.c IS NOT 1;
SELECT a.k, x.c, b.k FROM a LEFT JOIN x ON x.c = a.t JOIN a b ON x.c IS NULL;
SELECT a.k, x.c, b.k FROM a LEFT JOIN x ON x.c = a.t AND x.c IS NOT 1 JOIN a b ON b.k = a.k;
SELECT a.k, x.c FROM x RIGHT JOIN a ON x.c = a.t WHERE x.c IS NULL;
SELECT a.k, x.c FROM a FULL JOIN x ON x.c = a.t WHERE x.c IS NULL OR x.c = '1';
SELECT a.k, x.c FROM a JOIN x ON x.c = a.t WHERE x.c IS NOT NULL OR x.t = '1';
