-- What a change starts in tables that the process has not read (more than 4096 rows)
CREATE TABLE users(id INTEGER PRIMARY KEY, email TEXT UNIQUE, n INT DEFAULT 0);
CREATE TABLE projects(id INTEGER PRIMARY KEY, owner INT REFERENCES users(id) ON DELETE CASCADE, title TEXT);
CREATE TABLE tasks(id INTEGER PRIMARY KEY, project INT REFERENCES projects(id) ON DELETE CASCADE, who INT REFERENCES users(id) ON DELETE SET NULL ON UPDATE CASCADE, up INT REFERENCES tasks(id), title TEXT);
CREATE TABLE log(id INTEGER PRIMARY KEY, what TEXT);
CREATE VIRTUAL TABLE words USING fts5(title, content='tasks', content_rowid='id');
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 5000) INSERT INTO users(id, email) SELECT x, 'u' || x || '@example.org' FROM s;
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 6000) INSERT INTO projects SELECT x, 1 + x * 7 % 5000, 'project ' || x FROM s;
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 9000) INSERT INTO tasks SELECT x, 1 + x * 11 % 6000, CASE WHEN x % 3 THEN 1 + x % 5000 END, CASE WHEN x % 100 = 0 THEN x / 2 END, 'task ' || x || ' w' || (x % 77) FROM s;
WITH RECURSIVE s(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM s WHERE x < 5000) INSERT INTO log SELECT x, 'line ' || x FROM s;
CREATE INDEX p_owner ON projects(owner);
CREATE INDEX t_project ON tasks(project);
CREATE INDEX t_who ON tasks(who);
CREATE INDEX t_up ON tasks(up);
INSERT INTO words(words) VALUES ('rebuild');
-- process: ON DELETE and ON UPDATE of foreign keys, by one way and by several
PRAGMA foreign_keys = ON;
DELETE FROM projects WHERE id = 4000;
SELECT count(*) FROM tasks WHERE project = 4000;
DELETE FROM users WHERE id = 71;
SELECT (SELECT count(*) FROM projects WHERE owner = 71), (SELECT count(*) FROM tasks WHERE who = 71), (SELECT group_concat(id) FROM tasks WHERE id IN (70, 5070) AND who IS NULL);
UPDATE users SET id = 70001 WHERE id = 72;
SELECT id, who FROM tasks WHERE who = 70001 ORDER BY id;
DELETE FROM tasks WHERE id = 50;
DELETE FROM tasks WHERE id = 51;
-- process: a tree
PRAGMA foreign_keys = ON;
INSERT INTO tasks(id, project, up, title) VALUES (9001, 5, 9000, 'under 9000'), (9002, 5, 9001, 'under 9001');
INSERT INTO tasks(id, up) VALUES (9003, 9999);
UPDATE tasks SET up = 9002 WHERE id = 3;
UPDATE tasks SET up = 10002 WHERE id = 3;
DELETE FROM tasks WHERE id IN (9001, 9002);
DELETE FROM tasks WHERE id = 3 OR id = 9002;
SELECT count(*), max(id) FROM tasks;
-- process: in a transaction, with a savepoint
PRAGMA foreign_keys = ON;
BEGIN;
DELETE FROM projects WHERE owner = 8;
SAVEPOINT s;
DELETE FROM users WHERE id IN (15, 16);
SELECT count(*) FROM tasks WHERE who IN (15, 16);
ROLLBACK TO s;
SELECT count(*) FROM tasks WHERE who IN (15, 16);
DELETE FROM users WHERE id = 8;
COMMIT;
SELECT (SELECT count(*) FROM projects), (SELECT count(*) FROM tasks), (SELECT count(*) FROM tasks WHERE who IS NULL), (SELECT count(*) FROM users);
-- process: triggers that change other tables and their own
CREATE TRIGGER t_in AFTER INSERT ON tasks BEGIN INSERT INTO words(rowid, title) VALUES (new.id, new.title); UPDATE users SET n = n + 1 WHERE id = new.who; END;
CREATE TRIGGER t_out AFTER DELETE ON tasks BEGIN INSERT INTO words(words, rowid, title) VALUES ('delete', old.id, old.title); END;
CREATE TRIGGER t_new AFTER UPDATE OF title ON tasks BEGIN INSERT INTO words(words, rowid, title) VALUES ('delete', old.id, old.title); INSERT INTO words(rowid, title) VALUES (new.id, new.title); END;
CREATE TRIGGER u_n AFTER UPDATE OF n ON users WHEN new.n > 1 BEGIN INSERT INTO log(what) VALUES (new.email || ' has ' || new.n); UPDATE users SET n = 0 WHERE id = new.id; END;
CREATE TRIGGER p_no BEFORE UPDATE ON projects WHEN new.title IS NULL BEGIN SELECT RAISE(ABORT, 'a project has a title'); END;
-- process
INSERT INTO tasks(who, title) VALUES (20, 'fresh task'), (20, 'fresher one'), (21, 'task zebra');
SELECT max(id) FROM log;
-- process
SELECT * FROM log WHERE id > 4999;
SELECT rowid, title FROM words WHERE words MATCH 'fresh OR fresher OR zebra' ORDER BY rowid;
UPDATE tasks SET title = 'zebra crossing' WHERE id = 100;
DELETE FROM tasks WHERE title = 'fresher one' RETURNING who, title;
UPDATE projects SET title = NULL WHERE id = 5;
UPDATE projects SET title = 'five' WHERE id = 5;
UPDATE tasks SET who = 22 WHERE id = 7 RETURNING id, who;
-- process
SELECT rowid, title FROM words WHERE words MATCH 'fresh OR fresher OR zebra' ORDER BY rowid;
SELECT rowid FROM words WHERE words MATCH 'task' ORDER BY rowid DESC LIMIT 3;
SELECT id, title FROM projects WHERE id = 5;
SELECT id, email, n FROM users WHERE id IN (20, 21, 22);
-- process: commands of a keyword table from a query
INSERT INTO words(words, rowid, title) SELECT 'delete', id, title FROM tasks WHERE id BETWEEN 200 AND 202;
SELECT count(*) FROM words WHERE words MATCH 'task';
INSERT INTO words(words, rowid, title) SELECT CASE id WHEN 201 THEN NULL ELSE 'delete' END, id, title FROM tasks WHERE id = 201;
SELECT rowid, title FROM words WHERE words MATCH 'task AND w47' ORDER BY rowid LIMIT 4;
-- process: upserts
INSERT INTO users(email, n) VALUES ('u30@example.org', 5) ON CONFLICT(email) DO UPDATE SET n = excluded.n + users.n RETURNING id, n;
INSERT INTO users(email, n) VALUES ('u31@example.org', 1), ('new@example.org', 1), ('new@example.org', 1), ('u32@example.org', 1) ON CONFLICT(email) DO UPDATE SET n = n + 1;
INSERT INTO users(id, email) VALUES (33, 'other@example.org'), (6000, 'u34@example.org') ON CONFLICT DO NOTHING;
INSERT INTO users(id, email) VALUES (33, 'u35@example.org') ON CONFLICT(id) DO UPDATE SET email = excluded.email;
INSERT INTO users(id, email) VALUES (33, 'u33@example.com') ON CONFLICT(id) DO UPDATE SET email = excluded.email RETURNING *;
-- process
SELECT id, email, n FROM users WHERE id BETWEEN 30 AND 35 OR id > 4999 ORDER BY id;
SELECT what FROM log WHERE id > 5000;
PRAGMA integrity_check;
PRAGMA foreign_key_check;
