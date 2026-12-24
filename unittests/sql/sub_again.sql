-- correlated subqueries that run again and again: bound once, their memory let go of after each run
CREATE TABLE o(id INTEGER PRIMARY KEY, k INT, x INT, t TEXT);
INSERT INTO o VALUES (1,1,1,'a'),(2,2,3,'b'),(3,3,2,NULL),(4,1,9,'zz'),(5,2,4,'a'),(6,9,0,'ab');
CREATE TABLE p(id INTEGER PRIMARY KEY, k INT, y INT, s TEXT);
INSERT INTO p VALUES (1,1,1,'a'),(2,1,2,'b'),(3,2,2,'ab'),(4,3,1,'abc'),(5,2,7,'b'),(6,1,4,NULL);
CREATE INDEX p_k ON p(k);
CREATE TABLE q(id INTEGER PRIMARY KEY, n TEXT);
INSERT INTO q VALUES (1,'one'),(2,'two'),(4,'four');
-- a window function's query whose WHERE reads a column two levels out (was: the first row's answer for all)
SELECT o.id, (SELECT row_number() OVER (ORDER BY p.id) FROM p WHERE EXISTS (SELECT * FROM p v WHERE v.s LIKE o.t || '%') LIMIT 1) FROM o;
SELECT o.id, (SELECT sum(p.id) OVER (ORDER BY p.id DESC) FROM p WHERE EXISTS (SELECT 1 FROM p v WHERE v.s = o.t) LIMIT 1) FROM o;
-- joins, groups, limits that depend on the outer row, texts made in the subquery
SELECT o.id, (SELECT q.n || '/' || o.t || p.id FROM p JOIN q ON q.id = p.y WHERE p.k = o.k ORDER BY p.id DESC LIMIT 1) FROM o;
SELECT o.id, (SELECT q.n || '/' || o.id FROM p JOIN q ON q.id = p.y WHERE p.k = o.k AND p.y > o.x % 3 ORDER BY p.id LIMIT 1 OFFSET 1) FROM o;
SELECT o.id FROM o WHERE EXISTS (SELECT 1 FROM p JOIN q ON q.id = p.y WHERE p.k = o.k AND q.n <> o.t) ORDER BY o.id;
SELECT o.id, (SELECT group_concat(q.n || o.id, '+') FROM p LEFT JOIN q ON q.id = p.y AND q.id > o.x WHERE p.k = o.k) FROM o;
SELECT o.id, (SELECT upper(p.s) FROM p WHERE p.k = o.k GROUP BY upper(p.s) HAVING count(*) < o.id AND upper(p.s) > 'A' ORDER BY count(*), 1 LIMIT 1) FROM o;
SELECT o.id, (SELECT DISTINCT p.s || o.x FROM p WHERE p.k <= o.k ORDER BY 1 DESC LIMIT 1) FROM o;
SELECT o.id, (SELECT (SELECT q.n || p.s || o.t FROM q WHERE q.id = p.y) FROM p WHERE p.k = o.k ORDER BY p.y LIMIT 1) FROM o;
-- UPDATE: a row's new values are computed after the rows before it have changed
UPDATE o SET x = coalesce((SELECT b.x FROM o b WHERE b.id = o.id - 1), 100) + 1;
SELECT id, x FROM o;
UPDATE o SET x = (SELECT count(*) FROM o b WHERE b.id <= o.id), t = (SELECT q.n || '-' || o.t FROM q WHERE q.id = o.id);
SELECT id, x, t FROM o;
UPDATE p SET y = NOT EXISTS (SELECT * FROM p b WHERE b.y = p.k);
SELECT id, k, y FROM p;
UPDATE p SET k = (SELECT max(b.k) FROM p b WHERE b.k <> p.k), s = (SELECT b.s || p.id FROM p b WHERE b.id = p.id - 1 AND b.s IS NOT NULL) WHERE id > 1;
SELECT * FROM p;
SELECT id FROM p WHERE k = 3;
UPDATE p SET y = (SELECT count(*) FROM p b WHERE b.k = p.k AND b.y < 3) RETURNING id, y;
-- through a view, and with an error in the subquery
CREATE VIEW tops AS SELECT k, max(y) AS top FROM p GROUP BY k;
UPDATE p SET y = (SELECT top FROM tops WHERE tops.k = p.k) + 1;
SELECT id, k, y FROM p;
UPDATE p SET y = (SELECT nope FROM p b WHERE b.id = p.id);
UPDATE p SET y = (SELECT b.id, b.k FROM p b WHERE b.id = p.id);
UPDATE p SET y = (SELECT d.m FROM (SELECT k, sum(y) AS m FROM p GROUP BY k) d WHERE d.k = p.k) + 1;
SELECT id, k, y FROM p;
CREATE VIEW plain AS SELECT id AS i, y AS z FROM p;
UPDATE p SET y = coalesce((SELECT z FROM plain WHERE i = p.id - 1), 0) + 1;
SELECT id, k, y FROM p;
-- only one row changes: nothing stands in for it
UPDATE o SET x = (SELECT max(x) + 1 FROM o) WHERE id = 5;
SELECT id, x FROM o WHERE x > 5;
DELETE FROM o WHERE EXISTS (SELECT 1 FROM p JOIN q ON q.id = p.id WHERE p.k = o.k AND q.n > 'g');
SELECT id FROM o;
-- JSON made or read in a subquery stays JSON, also from the second run on; json_each's rows go after each run
CREATE TABLE u(id INTEGER PRIMARY KEY, j TEXT);
INSERT INTO u VALUES (1,'["x",{"a":1},[1,2],"[3]"]'),(2,'["yy","[4]"]'),(3,'[{"z":[5]}]'),(4,'[]'),(5,'{"k":[7,8],"l":"[9]"}');
SELECT json_object('id', id, 'names', (SELECT json_group_array(n) FROM q WHERE q.id <= u.id)) FROM u;
SELECT id, json_array((SELECT value FROM json_each(u.j) ORDER BY key DESC LIMIT 1)) FROM u;
SELECT id, (SELECT json_group_array(json(value)) FROM json_each(u.j) WHERE type IN ('object', 'array')) FROM u;
SELECT id, (SELECT group_concat(value || q.id) FROM q, json_each(u.j) WHERE q.id < u.id) FROM u;
SELECT id FROM u WHERE EXISTS (SELECT 1 FROM json_each(u.j) WHERE value = 'yy');
-- views and subqueries in FROM of a correlated subquery are stored once
SELECT o.id, (SELECT top FROM tops WHERE tops.k = o.k), (SELECT d.n FROM (SELECT k, count(*) AS n FROM p GROUP BY k) d WHERE d.k = o.k) FROM o;
SELECT count(DISTINCT x) > 1 FROM (SELECT (SELECT max(r) FROM (SELECT random() AS r) WHERE u.id) AS x FROM u);
-- a subquery's value as the key of a lookup, in WHERE and in a join
SELECT o.id, q.n FROM o LEFT JOIN q ON q.id = (SELECT p.id FROM p WHERE p.k = o.k ORDER BY p.y DESC LIMIT 1) ORDER BY o.id;
SELECT o.id, p.id FROM o JOIN p ON p.id = (SELECT max(id) FROM p b WHERE b.k < o.k) ORDER BY o.id;
SELECT o.id, (SELECT q.n FROM q WHERE q.id = (SELECT min(p.id) FROM p WHERE p.k = o.k)) FROM o;
