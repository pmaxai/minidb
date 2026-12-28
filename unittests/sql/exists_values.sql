-- EXISTS works out no results, so an error in them is none (SQLite); names in
-- them are still looked up.
CREATE TABLE r (id INTEGER PRIMARY KEY, v REAL, w TEXT);
INSERT INTO r VALUES (1, 1.5, 'a'), (2, 2.5, '{}'), (3, 3.5, NULL), (4, 2.5, '[1]');
SELECT EXISTS (SELECT json('x')), EXISTS (SELECT json(w) FROM r), EXISTS (SELECT json(w) FROM r LIMIT 1 OFFSET 2), EXISTS (SELECT json(w) FROM r LIMIT 1 OFFSET 4);
SELECT id, EXISTS (SELECT json(r.w || 'x') FROM r q WHERE q.v = r.v AND q.id <> r.id) FROM r;
SELECT id, EXISTS (SELECT json(q.w || 'x') FROM r q WHERE q.v > r.v) FROM r;
SELECT id, EXISTS (SELECT json(q.w || 'x') AS j FROM r q WHERE q.v > r.v ORDER BY j) FROM r;
SELECT id, EXISTS (SELECT count(*) FROM r q WHERE q.v > r.v) FROM r;
SELECT id, EXISTS (SELECT count(*) AS n FROM r q WHERE q.v >= r.v GROUP BY q.v HAVING n > 1) FROM r;
SELECT id, EXISTS (SELECT q.v AS n FROM r q WHERE q.v >= r.v GROUP BY n HAVING count(*) > 1) FROM r;
SELECT id, EXISTS (SELECT DISTINCT q.v FROM r q WHERE q.v >= r.v LIMIT 1 OFFSET 1) FROM r;
SELECT count(*) FROM r WHERE NOT EXISTS (SELECT abs(-9223372036854775808) FROM r q WHERE q.v = r.v AND q.id > r.id);
SELECT EXISTS (SELECT nosuch FROM r);
SELECT EXISTS (SELECT abs() FROM r);
SELECT EXISTS (SELECT (SELECT nosuch) FROM r);
-- (its ORDER BY, on a large table with a subquery: 28 Dec)
CREATE TABLE lt (id INTEGER PRIMARY KEY, a INT);
INSERT INTO lt WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 9000) SELECT i, i % 100 FROM n;
CREATE TABLE lu (id INTEGER PRIMARY KEY, a INT);
INSERT INTO lu SELECT id, a FROM lt WHERE id < 700;
SELECT EXISTS (SELECT id FROM lt WHERE EXISTS (SELECT 1 FROM lu WHERE lu.id = lt.a AND lu.a > 98) ORDER BY id);
SELECT EXISTS (SELECT id FROM lt WHERE (SELECT lu.a FROM lu WHERE lu.id = lt.a) > 99 ORDER BY id);
SELECT 1 WHERE EXISTS (SELECT id FROM lt WHERE (SELECT lu.a FROM lu WHERE lu.id = lt.a) > 98 ORDER BY a DESC);
SELECT EXISTS (SELECT (SELECT nosuch FROM lt) FROM lt);
