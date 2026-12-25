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
