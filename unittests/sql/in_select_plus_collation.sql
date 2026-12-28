-- lower(p) IN (SELECT q …) compares by q's collation, also when the values of
-- lower(p) have a copy.
CREATE TABLE t(id INTEGER PRIMARY KEY, q TEXT COLLATE NOCASE, r TEXT);
INSERT INTO t WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i<60) SELECT i, CASE i%2 WHEN 0 THEN 'Ab'||i ELSE 'cd'||i END, 'Ab'||i FROM c;
CREATE TABLE u(id INTEGER PRIMARY KEY, p TEXT, j TEXT);
INSERT INTO u WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i<6000) SELECT i, CASE i%3 WHEN 0 THEN 'aB'||(i%90) ELSE 'CD'||(i%90) END, json_object('k', 'aB'||(i%90)) FROM c;
SELECT count(*), sum(x.id) FROM u x WHERE lower(x.p) IN (SELECT +y.q FROM t y);
SELECT count(*), sum(x.id) FROM u x WHERE lower(x.p) IN (SELECT +y.q FROM t y);
SELECT count(*), sum(x.id) FROM u x WHERE lower(x.p) IN (SELECT y.q FROM t y WHERE y.id > 3);
SELECT count(*), sum(x.id) FROM u x WHERE lower(x.p) IN (SELECT y.r FROM t y);
SELECT count(*), sum(x.id) FROM u x WHERE lower(x.p) IN (SELECT y.r COLLATE NOCASE FROM t y);
SELECT count(*), sum(x.id) FROM u x WHERE json_extract(x.j, '$.k') IN (SELECT y.q FROM t y);
SELECT count(*), sum(x.id) FROM u x WHERE json_extract(x.j, '$.k') IN (SELECT y.q FROM t y);
SELECT count(*), sum(x.id) FROM u x WHERE json_extract(x.j, '$.k') IN (SELECT y.r FROM t y);
SELECT count(*), sum(x.id) FROM u x WHERE lower(x.p) NOT IN (SELECT +y.q FROM t y);
SELECT count(*), sum(x.id) FROM u x WHERE lower(x.p) COLLATE NOCASE IN (SELECT y.r FROM t y);
