-- Queries of a process that has not read the table yet (more than 4096 rows)
CREATE TABLE o(id INTEGER PRIMARY KEY, cust INT, at TEXT, status TEXT, total);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 9000) INSERT INTO o SELECT i * 2, i * 31 % 997, date('2022-01-01', '+' || (i / 9) || ' days'), CASE i % 20 WHEN 1 THEN 'open' WHEN 2 THEN NULL ELSE 'paid' END,
  CASE i % 50 WHEN 0 THEN 'text' WHEN 1 THEN NULL WHEN 2 THEN 9007199254740993 WHEN 3 THEN 9007199254740992.0 ELSE i * 7907 % 1000 / 10.0 END FROM n;
CREATE TABLE c(id INTEGER PRIMARY KEY, name TEXT, vip INT);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 5000) INSERT INTO c SELECT i, 'name ' || i, i % 25 = 0 FROM n;
CREATE INDEX o_cust ON o(cust);
CREATE INDEX o_at ON o(at);
CREATE UNIQUE INDEX c_name ON c(name);
-- process: rows that pass a condition, along the rowids and an index
SELECT id, status FROM o WHERE status = 'open' ORDER BY id DESC LIMIT 3;
SELECT id, status FROM o WHERE status IS NULL AND id < 9000 ORDER BY id DESC LIMIT 3 OFFSET 2;
SELECT id, status FROM o WHERE status = 'none' ORDER BY id LIMIT 3;
SELECT id, at FROM o WHERE status = 'open' ORDER BY at DESC, id LIMIT 4;
SELECT o.id, c.name FROM o JOIN c ON c.id = o.cust WHERE o.status = 'open' ORDER BY o.at DESC, o.id LIMIT 3;
SELECT o.id FROM o LEFT JOIN c ON c.id = o.cust AND c.vip WHERE c.id IS NULL AND o.status = 'open' ORDER BY o.id DESC LIMIT 3;
SELECT o.id FROM o JOIN c ON c.id = o.cust WHERE c.name = 'name 77' ORDER BY o.id LIMIT 4;
-- process: OFFSET over rows that are not read
SELECT id FROM o ORDER BY id LIMIT 3 OFFSET 8000;
SELECT id FROM o ORDER BY id DESC LIMIT 3 OFFSET 8998;
SELECT * FROM o LIMIT 3 OFFSET 8999;
SELECT * FROM o LIMIT 3 OFFSET 9000;
SELECT id FROM o LIMIT 0 OFFSET 5;
SELECT count(*) FROM (SELECT id FROM o LIMIT -1 OFFSET 8990);
-- process: counts, a range of rows that lie together
SELECT 'orders' AS what, count(*) FROM o UNION ALL SELECT 'vip', count(*) FROM c WHERE vip = 1 UNION ALL SELECT 'all', count(*) + 1 FROM c;
SELECT at, count(*), min(id) FROM o WHERE at >= '2024-03-01' AND at < '2024-03-04' GROUP BY at ORDER BY at;
-- process: conditions on values of all kinds
SELECT count(*), min(id), max(id) FROM o WHERE total BETWEEN 10 AND 20 AND status <> 'open';
SELECT count(*), min(id) FROM o WHERE total > 99.5;
SELECT count(*), min(id) FROM o WHERE total >= 9007199254740993;
SELECT count(*), min(id) FROM o WHERE total = 9007199254740992;
SELECT count(*), min(id) FROM o WHERE total IS NULL AND status = 'paid';
SELECT count(*), min(id) FROM o WHERE total IS NOT NULL AND status IS NOT NULL AND total < 1;
SELECT count(*), min(id) FROM o WHERE total NOT BETWEEN 1 AND 99;
SELECT count(*), min(id) FROM o WHERE status > 'open' AND total = 'text';
SELECT count(*), min(id) FROM o WHERE cust <= '5' AND at LIKE '2023%';
-- process: WITHOUT ROWID, rows in the order of the key; the newest value of each sensor
CREATE TABLE s(code TEXT PRIMARY KEY, kind INT) WITHOUT ROWID;
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM n WHERE i < 600) INSERT INTO s SELECT 'S' || printf('%04d', i * 7919 % 10007), i % 4 FROM n;
CREATE TABLE r(sensor TEXT, ts INT, v REAL, PRIMARY KEY (sensor, ts)) WITHOUT ROWID;
WITH RECURSIVE n(i) AS (SELECT 0 UNION ALL SELECT i + 1 FROM n WHERE i < 9999) INSERT INTO r SELECT 'S' || printf('%04d', (i % 500 + 1) * 7919 % 10007), i / 500 * 60, i * 37 % 1000 / 10.0 FROM n;
-- process
SELECT sensor, max(ts), v FROM r GROUP BY sensor ORDER BY sensor LIMIT 3;
SELECT sensor, count(*) FROM r GROUP BY sensor LIMIT 2 OFFSET 497;
SELECT s.code, r.ts, r.v FROM s JOIN r ON r.sensor = s.code AND r.ts = (SELECT max(ts) FROM r x WHERE x.sensor = s.code) WHERE s.kind = 1 ORDER BY s.code LIMIT 3;
SELECT s.code, r.ts FROM s LEFT JOIN r ON r.sensor = s.code AND r.ts = (SELECT min(ts) FROM r x WHERE x.sensor = s.code AND x.v > 90) ORDER BY s.code DESC LIMIT 4;
SELECT count(*), sum(r.v) FROM s JOIN r ON r.sensor = s.code AND r.ts = (SELECT max(ts) FROM r x WHERE x.sensor = s.code);
-- process: OFFSET from the end, after another query passed through the whole table (that is then read into memory)
CREATE TABLE off5(k INTEGER, v TEXT);
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 6000) INSERT INTO off5 SELECT x % 50, 'v' || x FROM s;
-- process: … here
SELECT count(*) FROM off5 WHERE v LIKE '%7';
SELECT k, v FROM off5 WHERE k >= 0 ORDER BY rowid DESC LIMIT 1 OFFSET 5;
SELECT min(r), max(r), count(*) FROM (SELECT rowid AS r FROM off5 ORDER BY rowid DESC LIMIT 5000 OFFSET 990);
