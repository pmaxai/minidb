-- Partial and expression indexes with DESC items give their rows in that
-- order, equal ones by rowid, and backwards for the other ORDER BY; an upsert's
-- ignored row uses up its AUTOINCREMENT number. Checked against SQLite.
CREATE TABLE o (id INTEGER PRIMARY KEY, st TEXT, at INT, who INT);
INSERT INTO o WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 40) SELECT i, CASE i % 3 WHEN 0 THEN 'open' WHEN 1 THEN 'done' END, nullif(i * 7 % 11, 5), i % 4 FROM c;
CREATE INDEX o1 ON o (at DESC) WHERE st = 'open';
CREATE INDEX o2 ON o (who, abs(at) DESC);
SELECT id, at FROM o WHERE st = 'open';
SELECT id, at FROM o WHERE st = 'open' LIMIT 3;
SELECT * FROM o WHERE st = 'open' AND at > 3;
SELECT id FROM o WHERE st = 'open' ORDER BY at DESC LIMIT 8;
SELECT id FROM o WHERE st = 'open' ORDER BY at LIMIT 8;
SELECT id, at FROM o WHERE who = 3;
SELECT id FROM o WHERE who IN (2, 1) AND abs(at) < 6;
SELECT id FROM o WHERE st = 'open' AND at IN (3, 9, 8);
CREATE TABLE u (k INTEGER UNIQUE, v TEXT);
CREATE INDEX u1 ON u (k DESC) WHERE k IS NOT NULL;
INSERT INTO u VALUES (1, 'x'), (2, 'y'), (5, 'z'), (3, 'w');
SELECT k, v FROM u WHERE k <> -1;
CREATE TABLE au (id INTEGER PRIMARY KEY AUTOINCREMENT, a INT, b TEXT NOT NULL);
INSERT OR IGNORE INTO au (a, b) VALUES (1, 'x'), (2, NULL), (3, 'y') ON CONFLICT DO NOTHING;
INSERT INTO au (a, b) VALUES (4, 'z');
SELECT id, a FROM au;
