-- result columns of FROM subqueries, CTEs and VALUES compare with their
-- expression's affinity (column refs keep theirs, other expressions none)
CREATE TABLE a(id INTEGER, x);
CREATE TABLE b(t TEXT, i INTEGER);
INSERT INTO a VALUES (1, 5), (2, '7'), (3, 9.0), (4, 'q');
INSERT INTO b VALUES ('5', 5), ('7', 7), ('9.0', 9), ('1', 1), ('2', 2);
SELECT count(*) FROM (SELECT x FROM a) s JOIN b ON s.x = b.t;
SELECT count(*) FROM (SELECT coalesce(x, x) AS x FROM a) s JOIN b ON s.x = b.t;
SELECT count(*) FROM (SELECT x + 0 AS x FROM a) s JOIN b ON s.x = b.t;
WITH s AS (SELECT id AS k FROM a) SELECT count(*) FROM b JOIN s ON s.k = b.t;
WITH s AS (SELECT CAST(x AS TEXT) AS k FROM a) SELECT count(*) FROM b JOIN s ON s.k = b.i;
WITH s AS (SELECT coalesce(x, x) AS k FROM a) SELECT b.t, s.k FROM b LEFT JOIN s ON b.t = s.k ORDER BY 1, 2;
SELECT count(*) FROM (SELECT coalesce(x, x) AS x FROM a) s WHERE s.x = '5';
SELECT * FROM (VALUES (5)) v JOIN b ON v.column1 = b.t;
