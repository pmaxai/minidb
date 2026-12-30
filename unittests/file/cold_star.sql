-- Tables in the file: a grouped join whose large table passes by once (starjoin.c
-- star_in_file, joingroups.c), the different values of an indexed column
-- (cold_cover.c), rows that an index gives in another order than their rowids'
CREATE TABLE u (id INTEGER PRIMARY KEY, name TEXT, city TEXT);
CREATE TABLE o (id INTEGER PRIMARY KEY, uid INT, at TEXT, total REAL, k INT);
CREATE TABLE i (oid INT, line INT, qty INT, PRIMARY KEY (oid, line)) WITHOUT ROWID;
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 700) INSERT INTO u SELECT v, 'user ' || v, 'city ' || (v % 6) FROM n;
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 9000) INSERT INTO o SELECT v, nullif(v * 7 % 710, 4), date('2024-01-01', (v / 30) || ' days'), v % 100 / 4.0, v * 31 % 7 FROM n;
WITH RECURSIVE n(v) AS (SELECT 3 UNION ALL SELECT v + 1 FROM n WHERE v < 24000) INSERT INTO i SELECT v / 3, v % 3, v % 9 FROM n WHERE v % 7;
CREATE TABLE w (id INTEGER PRIMARY KEY, code TEXT, g INT, n INT);
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 9000) INSERT INTO w SELECT v, 'code ' || v, v % 3, iif(v = 8000, 0.5, v % 10) FROM n;
CREATE TABLE z (code TEXT, x INT);
CREATE INDEX o_uid ON o (uid, k);
CREATE INDEX o_at ON o (at);
-- process
-- (more keys than the other table's rows let expect: they are grouped after the join)
SELECT w.g, count(*) FROM w LEFT JOIN z ON z.code = w.code GROUP BY w.g ORDER BY 1;
-- process
SELECT w.g, count(*), min(z.x) FROM w LEFT JOIN z ON z.code = w.code AND z.x = 3 WHERE z.x IS NULL GROUP BY w.g ORDER BY 1;
-- process
SELECT o.k, sum(w.n), count(*) FROM w JOIN o ON o.id = w.g GROUP BY o.k ORDER BY 1;
-- process
SELECT u.city, count(*), sum(o.total) FROM o JOIN u ON u.id = o.uid GROUP BY u.city ORDER BY 2 DESC, 1;
-- process
SELECT u.id, u.name, count(o.id), max(o.at) FROM u LEFT JOIN o ON o.uid = u.id GROUP BY u.id ORDER BY 3, 1 LIMIT 4;
-- process
SELECT o.id, o.at, sum(i.qty) AS q FROM o JOIN i ON i.oid = o.id GROUP BY o.id HAVING q > 14 ORDER BY q DESC, o.id LIMIT 4;
SELECT o.id, count(i.oid), sum(i.qty) FROM o LEFT JOIN i ON i.oid = o.id GROUP BY o.id HAVING count(i.oid) < 2 ORDER BY 2, 1 LIMIT 3;
-- process
SELECT substr(o.at, 1, 7) AS m, count(*), sum(i.qty) FROM i JOIN o ON o.id = i.oid JOIN u ON u.id = o.uid WHERE u.city <> 'city 3' GROUP BY m ORDER BY m LIMIT 4;
SELECT DISTINCT u.city FROM i JOIN o ON o.id = i.oid JOIN u ON u.id = o.uid ORDER BY 1;
-- process
SELECT count(*), sum(c) FROM (SELECT o.id, count(i.oid) AS c FROM o LEFT JOIN i ON i.oid = o.id AND i.line = 1 GROUP BY o.id);
-- process
SELECT count(DISTINCT uid), min(uid), max(uid) FROM o;
SELECT count(*), sum(x) FROM (SELECT DISTINCT uid AS x FROM o);
SELECT count(*) FROM (SELECT at FROM o GROUP BY at);
-- process
SELECT count(*) FROM u WHERE id NOT IN (SELECT uid FROM o);
SELECT count(*) FROM u WHERE id NOT IN (SELECT uid FROM o WHERE uid IS NOT NULL);
SELECT count(*) FROM u WHERE NOT EXISTS (SELECT 1 FROM o WHERE o.uid = u.id);
-- process
SELECT id FROM o WHERE id IN (3, 77, 8999) AND id IN (SELECT oid FROM i) ORDER BY id;
SELECT id, id IN (SELECT uid FROM o), id NOT IN (SELECT oid FROM i) FROM u WHERE id IN (4, 5, 699) ORDER BY id;
SELECT count(*) FROM u WHERE id < 9 AND city IN (SELECT at FROM o);
-- process
SELECT id FROM o WHERE k = 1 ORDER BY k DESC, id LIMIT 3;
-- process
SELECT group_concat(id) FROM (SELECT id FROM o WHERE k = 1 ORDER BY k DESC, id) WHERE id < 60;
-- process
DELETE FROM o WHERE uid = 9;
INSERT INTO o VALUES (9500, 800, '2025-01-01', 1.5, 2);
UPDATE u SET city = 'city 9' WHERE id = 10;
-- process
SELECT count(*) FROM u WHERE id NOT IN (SELECT uid FROM o WHERE uid IS NOT NULL);
SELECT count(DISTINCT uid) FROM o;
SELECT u.city, count(*) FROM o JOIN u ON u.id = o.uid GROUP BY u.city ORDER BY 2, 1 LIMIT 2;
SELECT id FROM o WHERE k = 2 ORDER BY k DESC, id DESC LIMIT 2;
-- process
SELECT o.id, u.name FROM o JOIN u ON u.id = o.uid LIMIT 3;
SELECT count(*) FROM (SELECT o.id, i.qty FROM i JOIN o ON o.id = i.oid WHERE o.k = 3 LIMIT 40);
-- process
SELECT u.id, o.id, coalesce(o.at, 'none') FROM u LEFT JOIN o ON o.uid = u.id WHERE o.id IS NULL ORDER BY u.id;
SELECT count(*), sum(length(x)) FROM (SELECT o.at || u.city AS x FROM o JOIN u ON u.id = o.uid);
-- process
SELECT uid, count(*) AS n FROM o GROUP BY uid ORDER BY n DESC, uid LIMIT 3;
SELECT uid % 5, count(*), count(uid), count(DISTINCT uid) FROM o GROUP BY 1;
-- process
SELECT uid FROM o EXCEPT SELECT id FROM u;
SELECT uid FROM o WHERE uid < 20 INTERSECT SELECT oid FROM i ORDER BY 1 DESC LIMIT 4;
-- groups by what is made of long texts, whose bytes are gone with their block
CREATE TABLE big (id INTEGER PRIMARY KEY, b TEXT);
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 4400) INSERT INTO big SELECT v, printf('%05d', v % 3000) || CASE v % 4 WHEN 0 THEN hex(zeroblob(2100)) ELSE '' END FROM n;
-- process
SELECT count(*), count(DISTINCT x), sum(n) FROM (SELECT substr(b, 1, 5) || 'z' AS x, count(*) AS n FROM big GROUP BY substr(b, 1, 5) || 'z');
-- a keyword search beside the large table: its ranks, and totals of them
CREATE VIRTUAL TABLE f USING fts5(body);
INSERT INTO f (rowid, body) SELECT id, CASE id % 3 WHEN 0 THEN 'alpha beta' WHEN 1 THEN 'beta gamma' ELSE 'delta' END FROM o WHERE id < 5000;
-- process
SELECT o.k, count(bm25(f)), count(*) FROM o JOIN f ON f.rowid = o.id WHERE f MATCH 'alpha OR gamma' AND o.k < 3 GROUP BY o.k ORDER BY 1;
SELECT count(*), sum(f.rank < 0) FROM f, o WHERE f MATCH 'alpha' AND o.id = f.rowid AND o.total > 3;
-- process: a LEFT JOIN by a key that a row without a partner has, too
SELECT o.id, a.id, d.id FROM o LEFT JOIN u a ON a.id = -o.id LEFT JOIN u d ON d.id = coalesce(a.id, 3) ORDER BY o.id LIMIT 3;
-- process
SELECT o.uid, count(d.id), count(*) FROM o LEFT JOIN u a ON a.id = -o.id LEFT JOIN w d ON d.id = coalesce(a.id, 3) GROUP BY o.uid ORDER BY 1 LIMIT 3;
