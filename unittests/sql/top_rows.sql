-- ORDER BY … LIMIT over many rows, by texts and computed values (topkeys.c),
-- and a join by long texts (access.c hash_long_texts)
CREATE TABLE big (id INTEGER PRIMARY KEY, note TEXT, day TEXT, kind TEXT, x REAL, n INT);
WITH RECURSIVE s(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM s WHERE v < 9000)
INSERT INTO big SELECT v, 'a long note ' || (v * 7919 % 9001), date('2020-01-01', '+' || (v * 31 % 700) || ' days'),
  CASE v % 5 WHEN 0 THEN 'open' WHEN 1 THEN NULL WHEN 2 THEN 'paid' ELSE 'sent' END, CASE v % 11 WHEN 0 THEN NULL ELSE v * 13 % 1000 / 8.0 END, v % 50 FROM s;
SELECT id, note FROM big ORDER BY note LIMIT 4;
SELECT id, note FROM big ORDER BY note DESC, id LIMIT 3 OFFSET 2;
SELECT id, kind FROM big ORDER BY kind, id LIMIT 3;
SELECT id, kind FROM big ORDER BY kind DESC LIMIT 5;
SELECT id, kind FROM big WHERE kind IS NOT NULL ORDER BY kind LIMIT 5;
SELECT id, day FROM big WHERE n < 25 ORDER BY day DESC, id DESC LIMIT 4;
SELECT id, x FROM big ORDER BY x DESC LIMIT 6;
SELECT id, x * n AS w FROM big ORDER BY x * n DESC, id LIMIT 4;
SELECT id, length(note) + n FROM big ORDER BY length(note) + n DESC LIMIT 4;
SELECT id FROM big ORDER BY kind LIMIT 0;
SELECT id FROM big WHERE n > 100 ORDER BY note LIMIT 3;
CREATE INDEX big_note ON big (note);
SELECT count(*), sum(a.id = b.id) FROM big a JOIN big b ON b.note = a.note;
SELECT a.id, b.id FROM big a LEFT JOIN big b ON b.note = a.note AND b.n < 10 ORDER BY a.id LIMIT 3;
UPDATE big SET note = 'a long note 5' WHERE id < 4;
SELECT a.id, count(*) FROM big a JOIN big b ON b.note = a.note GROUP BY a.id HAVING count(*) > 1;
