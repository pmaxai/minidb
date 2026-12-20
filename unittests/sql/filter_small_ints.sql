-- Integer filters on column copies whose blocks hold small integers
-- (the byte copy, colcache.c) next to blocks with NULL, text, reals and
-- larger values; constants in and out of the byte range.
CREATE TABLE t (id INTEGER PRIMARY KEY, cat INTEGER);
WITH RECURSIVE r(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM r WHERE i < 20000)
INSERT INTO t SELECT i, CASE
  WHEN i < 4096 THEN ((i * 37) % 256) - 128
  WHEN i BETWEEN 8192 AND 8299 THEN CASE i % 8 WHEN 0 THEN NULL WHEN 1 THEN 1000 WHEN 2 THEN -129 WHEN 3 THEN 127
    WHEN 4 THEN -128 WHEN 5 THEN 128 WHEN 6 THEN 'x' ELSE 2.5 END
  WHEN i >= 16384 AND i % 997 = 0 THEN 300
  ELSE i % 100 END FROM r;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat = -129;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat = -128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat = -5;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat = 0;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat = 7;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat = 99;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat = 127;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat = 128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat = 300;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat != -129;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat != -128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat != -5;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat != 0;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat != 7;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat != 99;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat != 127;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat != 128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat != 300;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat < -129;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat < -128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat < -5;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat < 0;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat < 7;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat < 99;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat < 127;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat < 128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat < 300;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat <= -129;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat <= -128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat <= -5;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat <= 0;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat <= 7;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat <= 99;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat <= 127;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat <= 128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat <= 300;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat > -129;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat > -128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat > -5;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat > 0;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat > 7;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat > 99;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat > 127;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat > 128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat > 300;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat >= -129;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat >= -128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat >= -5;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat >= 0;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat >= 7;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat >= 99;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat >= 127;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat >= 128;
SELECT count(*), sum(id), min(id), max(id) FROM t WHERE cat >= 300;
SELECT id FROM t WHERE cat = 7 AND id > 15000 ORDER BY id LIMIT 5;
UPDATE t SET cat = 500 WHERE id = 5000;
SELECT count(*), sum(id) FROM t WHERE cat > 100;
SELECT count(*), sum(id) FROM t WHERE cat = 0;
