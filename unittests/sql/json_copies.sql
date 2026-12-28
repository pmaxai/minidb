-- JSON made of constants in expressions whose values have copies (computed.c): it stays JSON in every row
CREATE TABLE t (id INTEGER PRIMARY KEY, a INT, c TEXT);
WITH RECURSIVE n(i) AS (VALUES (1) UNION ALL SELECT i + 1 FROM n WHERE i < 9000) INSERT INTO t SELECT i, CASE WHEN i % 4 = 0 THEN 5 END, 'x' || (i % 3) FROM n;
SELECT count(*) FROM t WHERE json_object('k0', CASE WHEN a > 3 THEN json_array(3) ELSE json_array() END) = '{"k0":"[]"}';
SELECT count(*) FROM t WHERE json_object('k0', CASE WHEN a > 3 THEN json_array(3) ELSE json_array() END) = '{"k0":[]}';
SELECT count(*) FROM t WHERE json_object('k0', CASE WHEN a > 3 THEN json_array(3) ELSE json_array() END) = '{"k0":[]}';
SELECT json_object('k0', CASE WHEN a > 3 THEN json_array(3) ELSE json_array() END) AS j, count(*) FROM t GROUP BY 1;
SELECT count(*) FROM t WHERE json_array(coalesce(a, json('{"a":1}')), c) = '[{"a":1},"x1"]';
SELECT count(*) FROM t WHERE json_array(coalesce(a, json('{"a":1}')), c) = '[{"a":1},"x1"]';
SELECT DISTINCT json_array(iif(a = 5, json('[1, 2]'), '[1, 2]'), json_extract('{"b":[7]}', '$.b')) AS j FROM t ORDER BY 1;
SELECT count(*) FROM t WHERE json_set('{"q":0}', '$.r', CASE a WHEN 5 THEN json('null') ELSE '[]' END) IN ('{"q":0,"r":null}', '{"q":0,"r":[]}');
SELECT count(*) FROM t WHERE json_set('{"q":0}', '$.r', CASE a WHEN 5 THEN json('null') ELSE '[]' END) IN ('{"q":0,"r":null}', '{"q":0,"r":[]}');
