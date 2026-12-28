-- +name keeps a column's collation, also as the first core's result: it is
-- the collation of the whole UNION ALL's column.
CREATE TABLE t4(id TEXT COLLATE NOCASE, up , name INTEGER, v NUMERIC);
INSERT INTO t4 VALUES('3',1,'x',1),('q',NULL,'B2',1),('q',NULL,'c2',1);
WITH r(a, b) AS NOT MATERIALIZED (SELECT +t.id, NULL FROM t4 t WHERE t.id = 3 UNION ALL SELECT upper(t.name), +t.id FROM t4 t WHERE t.up IS NULL) SELECT a, a < 'b', a<'C', b BETWEEN 1 AND '3' FROM r;
WITH r(a, b) AS NOT MATERIALIZED (SELECT t.id, NULL FROM t4 t WHERE t.id = 3 UNION ALL SELECT upper(t.name), +t.id FROM t4 t WHERE t.up IS NULL) SELECT a, a < 'b', a<'C', b BETWEEN 1 AND '3' FROM r;
WITH r(a, b) AS NOT MATERIALIZED (SELECT upper(t.name), +t.id FROM t4 t WHERE t.up IS NULL UNION ALL SELECT +t.id, NULL FROM t4 t WHERE t.id = 3) SELECT a, a < 'b', a<'C', b BETWEEN 1 AND '3' FROM r;
WITH r(a, b) AS NOT MATERIALIZED (SELECT upper(t.name), +t.id FROM t4 t WHERE t.up IS NULL) SELECT a, a < 'b', a<'C', b ='Q' FROM r;
