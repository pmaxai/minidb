-- Tables that share a key: SQLite looks up a by c's key, too (a.k = b.k AND b.k = c.k),
-- which decides the order of the loops, and so of the rows.
CREATE TABLE d (id INTEGER PRIMARY KEY, tenant INT NOT NULL, lang TEXT);
CREATE TABLE c (id INTEGER PRIMARY KEY, doc_id INT NOT NULL, pos INT, body TEXT, UNIQUE (doc_id, pos));
CREATE TABLE t (doc_id INT, tag TEXT, PRIMARY KEY (doc_id, tag)) WITHOUT ROWID;
CREATE TABLE m (user_id INT, tenant INT, role TEXT, PRIMARY KEY (user_id, tenant));
INSERT INTO d VALUES (1, 1, 'en'), (2, 1, 'de'), (3, 2, 'en'), (4, 3, 'en');
INSERT INTO c VALUES (1, 2, 1, 'a'), (2, 1, 1, 'b'), (3, 2, 0, 'c'), (4, 4, 0, 'd'), (5, 3, 2, 'e'), (6, 1, 0, 'f');
INSERT INTO t VALUES (2, 'x'), (1, 'y'), (2, 'b'), (4, 'x'), (3, 'z'), (1, 'a');
INSERT INTO m VALUES (7, 1, 'r'), (8, 1, 'w'), (7, 3, 'w'), (9, 2, 'r');
SELECT c.id, d.id, t.tag FROM c JOIN d ON d.id = c.doc_id JOIN t ON t.doc_id = c.doc_id;
SELECT c.id, d.id, t.tag FROM c JOIN d ON d.id = c.doc_id JOIN t ON t.doc_id = c.doc_id WHERE d.lang = 'en';
SELECT c.id, d.id, m.user_id, t.tag FROM c JOIN d ON d.id = c.doc_id JOIN m ON m.tenant = d.tenant JOIN t ON t.doc_id = c.doc_id WHERE m.user_id = 7 AND t.tag IN ('x', 'y');
SELECT c.id, d.id, m.user_id, t.tag FROM c JOIN d ON d.id = c.doc_id JOIN m ON m.tenant = d.tenant JOIN t ON t.doc_id = c.doc_id WHERE d.tenant = 1 AND m.user_id = 7;
-- (two tables with no index: the one that the third names goes first)
CREATE TABLE p (k INT, j INT);
CREATE TABLE q (k INT, j INT);
CREATE TABLE r (k INT, j INT, UNIQUE (k, j));
INSERT INTO p VALUES (3, 1), (1, 2), (2, 3), (1, 4);
INSERT INTO q VALUES (1, 5), (2, 6), (3, 7), (2, 8);
INSERT INTO r VALUES (1, 9), (3, 1), (2, 2), (1, 3);
SELECT p.j, q.j, r.j FROM p JOIN q ON q.k = p.k JOIN r ON r.k = q.k;
SELECT p.j, q.j, r.j FROM p JOIN q ON q.k = p.k JOIN r ON r.k = p.k;
SELECT p.j, q.j, r.j FROM q JOIN p ON q.k = p.k JOIN r ON r.k = q.k WHERE p.j > 1;
SELECT p.j, q.j, r.j FROM p JOIN q ON q.k = p.k JOIN r ON r.k = p.k WHERE p.k = 1;
SELECT p.j, q.j, r.j FROM q JOIN r ON r.k = q.k JOIN p ON p.k = r.k AND p.k < 3 WHERE r.j < 5;
