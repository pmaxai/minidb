-- RIGHT and FULL JOINs of small tables: which index the table on the right is
-- read by, and by which the rows without a partner come in the end.
CREATE TABLE p(id INTEGER PRIMARY KEY, a INT, b INT, s TEXT);
CREATE TABLE q(id INTEGER PRIMARY KEY, a INT, b INT, s TEXT);
INSERT INTO p(a, b, s) VALUES (3, 1, 'x'), (1, 2, 'y'), (2, 9, 'z');
INSERT INTO q(a, b, s) VALUES (5, 1, 'c'), (4, 7, 'b'), (9, 2, 'a'), (1, 8, 'e'), (2, 8, 'd');
SELECT p.id, q.id FROM p RIGHT JOIN q ON p.a = q.b;
SELECT p.id, q.id FROM p FULL JOIN q ON p.a = q.b;
CREATE INDEX qb ON q(b);
CREATE INDEX qa ON q(a);
SELECT p.id, q.id FROM p RIGHT JOIN q ON p.a = q.b;
SELECT p.id, q.id FROM p FULL JOIN q ON p.a = q.b;
SELECT p.id, q.s FROM p RIGHT JOIN q ON p.a = q.b;
SELECT p.id, q.id, q.a FROM p RIGHT JOIN q ON p.a = q.a;
SELECT p.id, q.id, q.s FROM p FULL JOIN q ON p.a = q.a;
SELECT p.id, q.id FROM p RIGHT JOIN q ON p.a = q.b AND p.b > 1;
SELECT p.id, q.id FROM p RIGHT JOIN q ON p.a < q.b;
SELECT p.id, q.id FROM p RIGHT JOIN q ON p.a < q.b WHERE q.id > 1;
CREATE INDEX pa ON p(a);
SELECT p.id, q.id FROM p RIGHT JOIN q ON p.a = q.b;
SELECT p.id, q.id FROM p FULL JOIN q ON p.a = q.b;
SELECT p.id, q.id FROM p LEFT JOIN q ON p.a = q.b;
SELECT p.id, q.id FROM q RIGHT JOIN p ON p.a = q.b;
SELECT count(*), q.id FROM p RIGHT JOIN q ON p.a = q.b;
SELECT p.s, q.id FROM p, p x RIGHT JOIN q ON x.b = q.id;
CREATE INDEX qba ON q(b, a);
SELECT p.id, q.id, q.a FROM p RIGHT JOIN q ON p.a = q.b;
SELECT p.id, q.id, q.a FROM p FULL JOIN q ON p.a = q.b;
