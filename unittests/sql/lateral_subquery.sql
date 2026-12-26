-- A subquery that reads json_each(outer.j) reads other rows each time: its
-- answers do not come from one run for all (subquery.c sub_from_alone)
CREATE TABLE o (id INTEGER PRIMARY KEY, x INT, j TEXT);
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 3000) INSERT INTO o SELECT v, v % 7, json_array(v % 5, v % 7, v % 11) FROM n;
SELECT sum(x) FROM (SELECT EXISTS (SELECT 1 FROM json_each(o.j) je WHERE je.value = o.x) AS x FROM o);
SELECT sum(x) FROM (SELECT EXISTS (SELECT 1 FROM json_each(o.j) je WHERE je.value < o.x AND je.key > 0) AS x FROM o);
SELECT sum(id * n) FROM (SELECT id, (SELECT count(*) FROM json_each(o.j) je WHERE je.value = o.x) AS n FROM o);
SELECT sum(id * n) FROM (SELECT id, (SELECT sum(je.key) FROM json_each(o.j) je WHERE je.value > o.x) AS n FROM o);
SELECT sum(id * n) FROM (SELECT id, (SELECT je.key FROM json_each(o.j) je WHERE je.value < o.x ORDER BY je.value DESC, je.key LIMIT 1) AS n FROM o);
SELECT sum(id * n) FROM (SELECT id, (SELECT count(*) FROM (SELECT value AS v FROM json_each(o.j)) q WHERE q.v < o.x) AS n FROM o);
SELECT sum(id * n) FROM (SELECT id, (SELECT count(*) FROM generate_series(1, o.x) q WHERE q.value < o.x) AS n FROM o);
SELECT sum(id * n) FROM (SELECT id, (SELECT count(*) FROM json_each('[1,2,3,4]') q WHERE q.value < o.x) AS n FROM o);
