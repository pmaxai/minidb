-- What every side of an OR says, joins and indexes use (parse_expr.c
-- or_common_terms)
CREATE TABLE part (id INTEGER PRIMARY KEY, brand TEXT, size INT);
CREATE TABLE line (id INTEGER PRIMARY KEY, part_id INT, qty INT, kind TEXT);
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 2000) INSERT INTO part SELECT v, 'b' || (v % 7), v % 50 FROM n;
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 9000) INSERT INTO line SELECT v, v * 7 % 2100, v % 40, CASE v % 3 WHEN 0 THEN 'air' WHEN 1 THEN 'sea' END FROM n;
SELECT count(*), sum(line.id), sum(part.id) FROM line, part WHERE (part.id = part_id AND brand = 'b1' AND qty < 9) OR (part_id = part.id AND brand = 'b2' AND qty BETWEEN 9 AND 20 AND size < 25) OR (part.ID = Part_Id AND size = 7);
SELECT count(*), sum(line.id) FROM line JOIN part ON (part.id = part_id AND brand = 'b1' AND kind = 'air') OR (part.id = part_id AND kind = 'sea');
SELECT count(*), sum(line.id), count(part.id) FROM line LEFT JOIN part ON (part.id = part_id AND brand = 'b1') OR (part.id = part_id AND size > qty);
SELECT count(*), sum(line.id) FROM line, part WHERE line.id < 300 AND ((part.id = part_id AND qty < 9) OR part.id = 4);
EXPLAIN QUERY PLAN SELECT * FROM line, part WHERE (part.id = part_id AND brand = 'b1') OR (part.id = part_id AND qty = 2);
CREATE INDEX line_qty ON line (qty);
SELECT count(*), sum(id) FROM line WHERE (qty = 5 AND kind = 'air') OR (kind = 'sea' AND qty = 5 AND id > 4000);
EXPLAIN QUERY PLAN SELECT id FROM line WHERE (qty = 5 AND kind = 'air') OR (kind = 'sea' AND qty = 5 AND id > 4000);
SELECT count(*) FROM line WHERE (qty = 5 AND nosuch = 1) OR (qty = 5 AND id = 7);
UPDATE line SET qty = -1 WHERE (qty = 5 AND kind = 'air') OR (kind = 'sea' AND qty = 5 AND id > 4000);
DELETE FROM line WHERE (qty = 6 AND kind = 'air') OR (qty = 6 AND kind IS NULL);
SELECT count(*), sum(qty) FROM line;
