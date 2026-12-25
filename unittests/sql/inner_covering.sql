-- a join reads an inner table without conditions by an index that holds all it needs: rows come in its order
CREATE TABLE t2(k INTEGER, w TEXT);
INSERT INTO t2 VALUES (1,'x'),(2,'y');
CREATE TABLE t1(k INTEGER, v TEXT, n REAL, UNIQUE (k, n));
INSERT INTO t1 VALUES (NULL,'a',3.0),(5,'b',1.5),(1,'c',2),(3,'d',0),(NULL,'e',1);
SELECT x.*, y.k FROM t2 x, t1 y;
SELECT x.w, y.k FROM t2 x JOIN t1 y ON x.k < y.k;
SELECT x.w, y.k FROM t2 x LEFT JOIN t1 y ON y.k > 0;
SELECT x.w, y.v FROM t2 x, t1 y;
SELECT group_concat(y.k) FROM t2 x, t1 y WHERE y.n > 0;
SELECT x.w, y.k, z.w FROM t2 x, t1 y, t2 z WHERE z.k <> x.k;
CREATE TABLE nb (id INT, x INT);
CREATE TABLE nd (id INTEGER PRIMARY KEY, y INT, p TEXT);
INSERT INTO nb VALUES (10, 4), (12, NULL), (4, 3), (8, 1), (8, 5), (1, 4), (12, 2), (3, 5);
INSERT INTO nd VALUES (1, 1, 'u'), (2, NULL, NULL), (3, 3, 'u'), (4, 1, 'U'), (5, 2, 'w3'), (6, 3, 'v'), (7, 3, 'U'), (8, 1, 'v'), (9, 2, 'w1');
SELECT s1.y, s1.id FROM nb AS s0 JOIN nd AS s1 ON s0.x = s1.y WHERE s1.id IS NOT NULL;
SELECT s.k0, s.k1 FROM (SELECT s1.y AS k0, s1.id AS k1 FROM nb AS s0 JOIN nd AS s1 ON s0.x = s1.y) AS s WHERE s.k1 IS NOT NULL;
