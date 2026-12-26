-- Correlated subqueries with bounds or several equalities, answered from
-- sorted rows (subranges.c), and LEFT JOIN … IS NULL (joinearly.c)
CREATE TABLE t (id INTEGER PRIMARY KEY, k INT, day TEXT, n INT, f REAL, c TEXT COLLATE NOCASE, x);
WITH RECURSIVE s(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM s WHERE v < 1200)
INSERT INTO t SELECT v, CASE WHEN v % 40 = 0 THEN NULL ELSE v % 23 END, date('2026-01-01', '+' || (v * 31 % 300) || ' days'), CASE WHEN v % 17 = 0 THEN NULL ELSE v * 37 % 101 - 20 END,
  v * 7 % 50 / 10.0, CASE v % 3 WHEN 0 THEN 'Ab' WHEN 1 THEN 'aB' ELSE 'c' END || (v % 4), CASE v % 5 WHEN 0 THEN CAST(v AS TEXT) WHEN 1 THEN v * 1.0 ELSE v END FROM s;
CREATE TABLE pick (id INTEGER PRIMARY KEY);
INSERT INTO pick VALUES (1), (7), (40), (333), (690), (1199), (1200);
SELECT count(*), sum(id) FROM t a WHERE NOT EXISTS (SELECT 1 FROM t b WHERE b.k = a.k AND b.day > a.day);
SELECT count(*), sum(id) FROM t a WHERE EXISTS (SELECT * FROM t b WHERE b.k = a.k AND b.id < a.id AND b.n > 78 LIMIT 1);
SELECT count(*), sum(id) FROM t a WHERE EXISTS (SELECT 1 FROM t b WHERE b.day = a.day AND b.k = a.k AND b.id <> a.id);
SELECT count(*), sum(id) FROM t a WHERE EXISTS (SELECT 1 FROM t b WHERE b.c = a.c AND b.x BETWEEN a.id + 1 AND a.id + 13);
SELECT count(*), sum(id) FROM t a WHERE NOT EXISTS (SELECT 1 FROM t b WHERE b.f > a.f);
SELECT * FROM (SELECT id, (SELECT sum(b.n) FROM t b WHERE b.k = a.k AND b.id <= a.id) AS s, (SELECT sum(b.f) FROM t b WHERE b.k = a.k AND b.day <= a.day) AS f,
  (SELECT avg(b.f) FROM t b WHERE b.k = a.k AND b.day >= a.day) AS g, (SELECT count(*) FROM t b WHERE b.k = a.k AND b.id > a.id) AS c FROM t a) WHERE id IN (SELECT id FROM pick);
SELECT * FROM (SELECT id, (SELECT max(b.day) FROM t b WHERE b.k = a.k AND b.day < a.day) AS p, (SELECT min(b.n) FROM t b WHERE b.k = a.k AND b.id > a.id) AS q,
  (SELECT coalesce(sum(b.n), 0) || '/' || count(b.n) FROM t b WHERE b.k = a.k AND b.day BETWEEN date(a.day, '-30 days') AND a.day) AS w,
  (SELECT count(*) - count(b.n) FROM t b WHERE b.c = a.c AND b.id <> a.id) AS d FROM t a) WHERE id IN (SELECT id FROM pick);
SELECT * FROM (SELECT id, (SELECT b.id FROM t b WHERE b.k = a.k AND b.id < a.id ORDER BY b.id DESC LIMIT 1) AS l, (SELECT b.n FROM t b WHERE b.k = a.k AND b.day > a.day ORDER BY b.day, b.id DESC LIMIT 1) AS m,
  (SELECT b.id FROM t b WHERE b.k = a.k AND b.c = a.c ORDER BY b.n DESC, b.id LIMIT 1) AS o FROM t a) WHERE id IN (SELECT id FROM pick);
SELECT sum(p IS NULL), sum(p) FROM (SELECT (SELECT total(b.f) FROM t b WHERE b.k = a.n AND b.f < a.f * 2) AS p FROM t a);
SELECT count(*), sum(a.id) FROM t a LEFT JOIN t b ON b.k = a.k AND b.id > a.id WHERE b.id IS NULL;
SELECT count(*), sum(a.id) FROM t a LEFT JOIN t b ON b.k = a.k AND b.n > a.n LEFT JOIN pick p ON p.id = a.id WHERE b.k IS NULL AND a.id > 50;
SELECT count(*), sum(a.id) FROM t a LEFT JOIN t b ON b.k = a.k AND b.id = a.id + 23 WHERE b.n IS NULL;
UPDATE t AS a SET n = (SELECT count(*) FROM t b WHERE b.k = a.k AND b.id < a.id);
SELECT sum(n), max(n), sum(n * id) FROM t;
UPDATE t AS a SET n = (SELECT sum(b.n) FROM t b WHERE b.k = a.k AND b.id < a.id) WHERE id % 7 < 3;
SELECT count(n), sum(n % 1000) FROM t;
