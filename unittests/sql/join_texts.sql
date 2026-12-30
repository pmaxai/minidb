-- Conditions of joins that make texts for each pair of rows, and joins that come in the order of their rowids (joinplan.c, scanorder.c sorted_prefix)
CREATE TABLE q(id INTEGER PRIMARY KEY, s TEXT, n INT); WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i < 60) INSERT INTO q SELECT i, 'w' || (i % 15), i % 7 FROM n;
SELECT count(*) FROM q a, q b, q c WHERE a.id < 20 AND b.s < c.s || a.s;
SELECT count(*) FROM q a, q b WHERE lower(a.s) || b.n IN ('w11', 'w22', 'w33', 'w44', 'w55', 'w14', 'w61', 'w72', 'w83', 'w94', 'w105');
SELECT count(*) FROM q a, q b WHERE a.s || b.s LIKE '%1w' || a.n || '%';
SELECT count(*) FROM q a, q b WHERE json_extract('{"a":' || a.n || '}', '$.a') = b.n;
SELECT count(*) FROM q a LEFT JOIN q b ON upper(a.s) = upper(b.s) || '' WHERE printf('%d-%s', a.id, b.s) > '3';
SELECT count(*) FROM q a, q b WHERE date('2024-01-01', '+' || a.n || ' days') < date('2024-01-01', '+' || b.n || ' days');
SELECT count(*) FROM q a, q b WHERE CAST(a.n AS TEXT) || 'x' = b.n || 'x';
SELECT count(*) FROM q a, q b WHERE a.s || b.s GLOB 'w1*w[23]';
SELECT count(*) FROM q a, q b WHERE replace(a.s, 'w', b.s) BETWEEN 'w1' || b.n AND 'w9';
SELECT count(*) FROM q a, q b WHERE CASE WHEN a.n > b.n THEN a.s || '1' ELSE substr(b.s, 2) END IN ('w11', '3', '4');
SELECT count(*) FROM q a, q b WHERE a.s || '' = b.s AND EXISTS (SELECT 1 FROM q c WHERE c.s = b.s || '' AND c.id > a.id);
SELECT a.id, b.id FROM q a JOIN q b ON b.id > a.id AND a.s || b.s <> 'x' ORDER BY a.id, b.id LIMIT 3;
SELECT a.id, b.id FROM q a JOIN q b ON b.id > a.id AND a.s || b.s <> 'x' ORDER BY a.id DESC, b.id LIMIT 3;
SELECT a.id, b.id, c.id FROM q a JOIN q b ON b.n = a.n JOIN q c ON c.id > b.id ORDER BY a.id, b.id, c.id LIMIT 4;
SELECT a.id, b.id, c.id FROM q a LEFT JOIN q b ON b.id = a.n * 20 JOIN q c ON c.id > a.id ORDER BY a.id, b.id, c.id LIMIT 4 OFFSET 57;
SELECT a.id, b.id, c.id, d.id FROM q a JOIN q b ON b.id > a.id + 1, q c JOIN q d ON c.s LIKE 'W_' WHERE c.s >= d.s AND c.s < d.s || '2' AND abs(a.n - 5) < 3 ORDER BY a.id, b.id, c.id, d.id LIMIT 1;
-- (a comparison with a table function's column does not make its LEFT JOIN an inner one: the order of the rows)
CREATE TABLE lj (a, d); INSERT INTO lj VALUES (1, 'x'), (0, 'y'), (7, 'z'), (0, 'w');
SELECT q.a, j.value FROM lj q LEFT JOIN json_each('[1,2,"a",null]') j ON q.a = j.key WHERE 2 >= j.value;
SELECT q.d, count(*) FROM lj q LEFT JOIN json_each('[5,6]') j ON q.a = j.key WHERE j.value > 1 GROUP BY j.value > 0;
