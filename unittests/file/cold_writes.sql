-- Tables of more than 4096 rows that a process has not read yet (cold_write.c)
CREATE TABLE u(id INTEGER PRIMARY KEY, name TEXT, team INT);
WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 6000) INSERT INTO u SELECT i, 'a longer name of the user ' || i, CASE WHEN i % 7 THEN i % 5 END FROM c;
CREATE TABLE src(id INTEGER PRIMARY KEY, uid INT, t TEXT);
WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 9000) INSERT INTO src SELECT i, i % 5000 + 1, 'some text that belongs to ' || i FROM c;
CREATE TABLE dst(id INTEGER PRIMARY KEY, uid INT REFERENCES u(id), t TEXT);
CREATE INDEX u_team ON u(team);
CREATE INDEX src_uid ON src(uid);
-- process: each parent is looked up while the rows of src wait to be stored
PRAGMA foreign_keys = ON;
INSERT INTO dst(uid, t) SELECT uid, t FROM src WHERE id BETWEEN 100 AND 105;
SELECT * FROM dst;
-- process: UPDATE … FROM names the rows by its join
UPDATE src SET t = u.name FROM u WHERE u.id = src.uid AND src.id IN (7, 8, 6000);
SELECT * FROM src WHERE id IN (7, 8, 9, 6000);
-- process: partners that are there, with NULL in the column asked for
SELECT s.id, u.id, u.team FROM src s LEFT JOIN u ON u.id = s.uid WHERE u.team IS NULL AND s.id < 30 ORDER BY s.id;
SELECT count(*), count(u.id) FROM src s LEFT JOIN u ON u.id = s.uid WHERE u.team IS NULL;
-- process: a transaction and what it reads of its own changes
BEGIN;
UPDATE src SET uid = 77777 WHERE id = 5;
DELETE FROM src WHERE id = 6;
INSERT INTO src VALUES (9500, 77777, 'new');
SELECT id, uid FROM src WHERE uid = 77777;
SELECT id FROM src WHERE id BETWEEN 4 AND 8;
SAVEPOINT s;
UPDATE src SET uid = 88888 WHERE uid = 77777;
SELECT count(*) FROM src WHERE uid IN (77777, 88888);
ROLLBACK TO s;
SELECT count(*), max(id) FROM src;
COMMIT;
-- process
SELECT id, uid FROM src WHERE uid = 77777;
SELECT count(*), max(id) FROM src;
-- process: definitions change, the rows stay as they are in the file
ALTER TABLE src ADD COLUMN extra TEXT;
ALTER TABLE src RENAME COLUMN t TO body;
DROP INDEX src_uid;
-- process
SELECT * FROM src WHERE id IN (1, 9500);
UPDATE src SET extra = 'x' WHERE id = 1;
SELECT count(*), count(extra), min(length(body)) FROM src;
PRAGMA integrity_check;
-- process: a NULL that becomes the default meets the row that has it
CREATE TABLE b(k INTEGER, v TEXT NOT NULL DEFAULT 'dflt');
WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM c WHERE i < 6000) INSERT INTO b SELECT i, CASE i WHEN 4000 THEN 'dflt' ELSE 'v' || i END FROM c;
CREATE UNIQUE INDEX b_v ON b(v);
CREATE TABLE b2(k INTEGER, w INT NOT NULL ON CONFLICT REPLACE DEFAULT (3 * 7));
INSERT INTO b2 SELECT k, k FROM b;
CREATE UNIQUE INDEX b2_w ON b2(w);
-- process
INSERT OR REPLACE INTO b(k, v) VALUES (-1, NULL);
-- process
INSERT INTO b2(k, w) VALUES (-2, NULL);
-- process
SELECT rowid, * FROM b WHERE k < 0 OR k = 4000;
SELECT rowid, * FROM b2 WHERE k < 0 OR k = 21;
PRAGMA integrity_check;
-- process: the last rows go in a transaction, the next one gets their number
BEGIN;
DELETE FROM b2 WHERE rowid > 5990;
INSERT INTO b2 VALUES (-3, 77001) RETURNING rowid;
DELETE FROM b2 WHERE rowid > 5985;
INSERT INTO b2 VALUES (-4, 77002), (-5, 77003) RETURNING rowid;
COMMIT;
-- process
SELECT rowid, * FROM b2 WHERE rowid < 3 OR k < 0;
SELECT count(*), max(rowid) FROM b2;
PRAGMA integrity_check;
-- process: AUTOINCREMENT numbers are not used again after every row went
CREATE TABLE au(id INTEGER PRIMARY KEY AUTOINCREMENT, n INT);
INSERT INTO au(n) SELECT k FROM b;
-- process
DELETE FROM au;
-- process
INSERT INTO au(n) VALUES (1) RETURNING id;
BEGIN;
DELETE FROM au;
INSERT INTO au(n) VALUES (2) RETURNING id;
COMMIT;
SELECT * FROM sqlite_sequence;
