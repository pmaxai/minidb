-- Unknown names suggest the closest name (2 edits or fewer) and list the
-- valid ones (SPEC stage 9).
CREATE TABLE users (id INTEGER, name TEXT);
CREATE TABLE orders (id INTEGER, user_id INTEGER);
SELECT nmae FROM users;
SELECT * FROM user;
SELECT uper(name) FROM users;
SELECT nme FROM users u JOIN orders o ON o.user_id = u.id;
SELECT cont(*) FROM users;
INSERT INTO users (nam) VALUES (1);
UPDATE users SET nme = 1;
WITH recent AS (SELECT 1) SELECT * FROM recnt;
