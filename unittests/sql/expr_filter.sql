-- WHERE that compares expressions, tested on column copies (colexpr.c,
-- scan_cc.c); short searches in texts (bytes_find); percentiles
CREATE TABLE big (id INTEGER PRIMARY KEY, a INT, b INT, r REAL, s TEXT, t TEXT, x);
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 5000)
INSERT INTO big SELECT v, v * 7 % 101 - 50, CASE WHEN v % 13 = 0 THEN NULL ELSE v * 31 % 97 END, v % 40 / 4.0, 'name ' || (v * 17 % 50), CASE WHEN v % 9 = 0 THEN NULL ELSE 'name ' || (v % 50) END,
  CASE v % 4 WHEN 0 THEN v WHEN 1 THEN v / 2.0 WHEN 2 THEN CAST(v AS TEXT) ELSE NULL END FROM n;
SELECT count(*), sum(id) FROM big WHERE a > b;
SELECT count(*), sum(id) FROM big WHERE a * 2 + b > r * 10 AND s = t;
SELECT count(*), sum(id) FROM big WHERE s < t OR b IS NULL AND a > r;
SELECT count(*), sum(id) FROM big WHERE NOT (a <= b) AND abs(a) BETWEEN r AND b;
SELECT count(*), sum(id) FROM big WHERE x > a;
SELECT count(*), sum(id) FROM big WHERE CASE WHEN a > b THEN r ELSE a END > 5;
SELECT count(*), sum(id) FROM big WHERE (a, r) > (10, 2.5);
SELECT count(*), sum(id) FROM big WHERE (s, id) <= ('name 3', 100);
SELECT count(*), sum(id) FROM big WHERE (b, a) >= (a, b);
SELECT id FROM big WHERE a > b AND s LIKE '%1%' ORDER BY id DESC LIMIT 4;
SELECT id FROM big WHERE a = b LIMIT 3;
SELECT sum(CASE WHEN a > b THEN a ELSE -b END), max(CASE WHEN s > t THEN r END) FROM big;
SELECT a > b, count(*) FROM big GROUP BY a > b ORDER BY 1;
SELECT count(*) FROM big WHERE abs(a - 9223372036854775807) > b;
SELECT count(*) FROM big WHERE replace(s, 'name ', '') > '5';
SELECT replace('aaaaaaaaaaaaaaaaaaaaaaaaaab', 'aab', 'X'), replace('abcabc', 'bc', ''), replace('ab', 'abc', 'x'), instr('aaaaaaaaaaaaaaaaaaaaaaaaaaaab', 'ab'), instr('abc', 'c'), instr('abc', 'abcd');
SELECT median(a), percentile(r, 25), percentile_cont(b, 0.9), percentile_disc(id, 0.123), median(x) FILTER (WHERE typeof(x) <> 'text') FROM big;
SELECT b % 3 AS g, median(a) FROM big GROUP BY g ORDER BY g;
SELECT median(7), percentile(a, 0), percentile(a, 100) FROM big;
DELETE FROM big WHERE a > b + 40;
UPDATE big SET a = b WHERE a < r AND b > 90;
SELECT count(*), sum(a) FROM big WHERE a >= b;
