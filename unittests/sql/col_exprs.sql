-- aggregates and keys computed from the column copies (colexpr.c), and texts found by GLOB and instr()
CREATE TABLE t(id INTEGER PRIMARY KEY, a INTEGER, b INT, r REAL, s TEXT, big INTEGER, m);
WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 6000)
INSERT INTO t SELECT i, i % 13, CASE WHEN i % 7 THEN i % 100 END, i / 8.0, CASE i % 4 WHEN 0 THEN 'open' WHEN 1 THEN 'paid' WHEN 2 THEN 'a text of its own ' || i % 9 END,
  9223372036854775807 - i % 3 * 4611686018427387904, CASE i % 50 WHEN 0 THEN '5' WHEN 1 THEN x'31' WHEN 2 THEN 'x' ELSE i % 5 END FROM c;
SELECT count(*) FILTER (WHERE s = 'open'), count(*) FILTER (WHERE b > 50), sum(r) FILTER (WHERE a < 3) FROM t;
SELECT sum(CASE WHEN s = 'open' THEN r ELSE 0 END), sum(CASE WHEN s = 'paid' THEN 1 ELSE 0 END), count(CASE WHEN s = 'a text of its own 3' THEN 1 END) FROM t;
SELECT sum(a * b), sum(a - b), avg(r * 1.5), sum(b / 3), sum(b % 7), sum(-a), max(r / a), min(b / 0) FROM t;
SELECT total(big + 1), max(big * 2), min(big - 9223372036854775807), sum(big / 1000000000000) FROM t;
SELECT sum(m + 1), sum(m), count(m > 2), avg(CASE WHEN m > 2 THEN m ELSE a END) FROM t;
SELECT sum(b > 50), sum(s IS NULL), sum(s = 'open' AND b > 10), total(NOT b), sum(b IN (1, 2, 3)), sum(b BETWEEN 5 AND 9) FROM t;
SELECT min(CASE WHEN a > 5 THEN s END), max(s) FILTER (WHERE b < 5), count(coalesce(b, m)), sum(ifnull(b, 0)), sum(iif(a > 5, a, -1)) FROM t;
SELECT s, sum(CASE WHEN b > 50 THEN 1 ELSE 0 END), sum(r * 2) FROM t GROUP BY s ORDER BY s LIMIT 4;
SELECT a % 5 + 1 AS k, count(*), sum(b) FROM t GROUP BY k ORDER BY k;
SELECT CASE s WHEN 'open' THEN 1 WHEN 'paid' THEN 2 ELSE 3 END AS k, count(*), max(b + a) FROM t GROUP BY k ORDER BY k;
SELECT a, sum(a * r) / count(*) FROM t WHERE b > 20 GROUP BY a HAVING sum(b * 2) > 60 ORDER BY 1 LIMIT 3;
SELECT sum(big * a) FROM t;
SELECT sum(CASE WHEN a > 100 THEN b END), avg(CASE WHEN a > 100 THEN b END), count(CASE WHEN a > 100 THEN b END) FROM t;
SELECT count(*) FROM t WHERE s GLOB '*own 3';
SELECT count(*), min(id) FROM t WHERE s GLOB 'a text*' AND a = 3;
SELECT count(*) FROM t WHERE s GLOB '*TEXT*';
SELECT count(*) FROM t WHERE s NOT GLOB '*pen*';
SELECT count(*) FROM t WHERE instr(s, 'own 4') > 0;
SELECT count(*) FROM t WHERE instr(s, 'pa') = 0 AND b < 30;
SELECT count(*) FROM t WHERE instr(m, 'x');
SELECT id FROM t WHERE id NOT IN (SELECT a FROM t) ORDER BY id LIMIT 3;
