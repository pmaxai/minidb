-- The plan of a subquery that runs for each row is made again after 16 runs
-- (joincost.c): each run has to give what a statement of its own gives.
CREATE TABLE docs (id INTEGER PRIMARY KEY, tenant INT NOT NULL, lang TEXT);
CREATE TABLE chunks (id INTEGER PRIMARY KEY, doc_id INT NOT NULL, pos INT, n INT, UNIQUE (doc_id, pos));
CREATE TABLE tags (doc_id INT, tag TEXT, PRIMARY KEY (doc_id, tag)) WITHOUT ROWID;
CREATE TABLE marks (q INT, chunk_id INT, score INT, PRIMARY KEY (q, chunk_id));
CREATE TABLE q (id INTEGER PRIMARY KEY, tenant INT);
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 1500) INSERT INTO docs SELECT i, i * 7 % 40, CASE i % 3 WHEN 0 THEN 'en' WHEN 1 THEN 'de' ELSE 'fr' END FROM s;
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 9000) INSERT INTO chunks SELECT i, (i - 1) / 6 + 1, (i - 1) % 6, i * 7919 % 1000 FROM s;
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 3000) INSERT OR IGNORE INTO tags SELECT i * 31 % 1500 + 1, 'tag' || (i % 25) FROM s;
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 2500) INSERT OR IGNORE INTO marks SELECT i % 60, i * 104729 % 9000 + 1, i % 6 FROM s;
WITH RECURSIVE s(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM s WHERE i < 40) INSERT INTO q SELECT i, i * 3 % 40 FROM s;
SELECT q.id, (SELECT count(*) FROM chunks c JOIN docs d ON d.id = c.doc_id LEFT JOIN marks m ON m.chunk_id = c.id WHERE m.q = q.id AND c.pos < 4) FROM q;
SELECT q.id, (SELECT min(c.n) FROM chunks c LEFT JOIN marks m ON m.chunk_id = c.id AND m.score > 2 WHERE c.doc_id = q.id * 5 AND m.q IS NULL) FROM q;
SELECT q.id, (SELECT sum(c.n) FROM chunks c JOIN docs d ON d.id = c.doc_id WHERE d.tenant = q.tenant AND c.doc_id IN (SELECT t.doc_id FROM tags t WHERE t.tag = 'tag3')) FROM q;
SELECT q.id, (SELECT count(*) FROM chunks c JOIN docs d ON d.id = c.doc_id JOIN tags t ON t.doc_id = d.id WHERE d.tenant = q.tenant AND EXISTS (SELECT 1 FROM tags t2 WHERE t2.doc_id = c.doc_id AND t2.tag = 'tag7') AND c.id NOT IN (SELECT m.chunk_id FROM marks m WHERE m.score = 4)) FROM q;
SELECT q.id FROM q WHERE EXISTS (SELECT 1 FROM chunks c JOIN docs d ON d.id = c.doc_id LEFT JOIN marks m ON m.chunk_id = c.id WHERE d.tenant = q.tenant AND m.q = q.id AND c.n < 500);
SELECT q.id, (SELECT c.id FROM chunks c JOIN docs d ON d.id = c.doc_id JOIN tags t ON t.doc_id = c.doc_id WHERE d.tenant = q.tenant AND t.tag IN ('tag1', 'tag2') ORDER BY c.n, c.id LIMIT 1) FROM q;
