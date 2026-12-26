-- views, WITH tables and FROM subqueries with subqueries among their columns become part of the query (fold_sub.c)
CREATE TABLE users (id INTEGER PRIMARY KEY, name TEXT, country TEXT);
CREATE TABLE posts (id INTEGER PRIMARY KEY, user_id INT, title TEXT, score INT);
CREATE TABLE comments (id INTEGER PRIMARY KEY, post_id INT, v INT);
CREATE INDEX c_post ON comments (post_id);
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 50) INSERT INTO users SELECT i, 'user ' || i, substr('DEFRIT', 1 + i % 3 * 2, 2) FROM g;
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 6000) INSERT INTO posts SELECT i, 1 + i * 7 % 50, 'post ' || i, i * 31 % 997 FROM g;
WITH RECURSIVE g(i) AS (SELECT 1 UNION ALL SELECT i + 1 FROM g WHERE i < 9000) INSERT INTO comments SELECT i, 1 + i * i % 6000, i % 17 FROM g;
CREATE VIEW stats AS SELECT p.id, p.user_id, title, score, (SELECT count(*) FROM comments WHERE post_id = p.id) AS n, (SELECT name FROM users WHERE id = p.user_id) AS author,
  (SELECT group_concat(v) FROM (SELECT v FROM comments c WHERE c.post_id = p.id ORDER BY v)) AS vs FROM posts p;
CREATE VIEW commented AS SELECT id, n + 1 AS n, author, EXISTS (SELECT 1 FROM comments WHERE post_id = s.id AND v > 15) AS high FROM stats s WHERE n > 0;
SELECT id, title FROM stats ORDER BY id LIMIT 3;
SELECT * FROM stats WHERE id = 2;
SELECT id, n, author FROM stats WHERE n > 7 AND score > 500 ORDER BY n DESC, id LIMIT 4;
SELECT count(*), sum(n), max(author) FROM stats;
SELECT n, count(*) FROM stats GROUP BY n ORDER BY n LIMIT 4;
SELECT * FROM commented ORDER BY id DESC LIMIT 3;
SELECT count(*), sum(high), max(n) FROM commented WHERE author LIKE '%7';
SELECT s.id, s.n, u.country FROM stats s JOIN users u ON u.id = s.user_id WHERE u.id = 7 AND s.score > 960 ORDER BY s.id;
SELECT u.id, s.id FROM users u JOIN stats s ON s.n = u.id AND s.id < 40 WHERE u.id > 1 ORDER BY 1, 2;
SELECT id, (SELECT max(v) FROM comments WHERE post_id = s.id AND v < s.n) FROM stats s WHERE id IN (2, 5, 10);
WITH w AS (SELECT id, (SELECT sum(v) FROM comments WHERE post_id = q.id) AS total FROM posts q) SELECT * FROM w WHERE total > 60 ORDER BY total DESC, id LIMIT 3;
SELECT y, sum(id) FROM (SELECT id, (SELECT country FROM users u WHERE u.id = user_id) AS y FROM posts) GROUP BY y;
WITH comments AS (SELECT 1 AS post_id, 2 AS v) SELECT id, n FROM stats WHERE id < 4;
SELECT id FROM stats WHERE nope = 1;
UPDATE posts SET score = (SELECT n FROM stats WHERE stats.id = posts.id) WHERE id < 5;
SELECT id, score FROM posts WHERE id < 6;
