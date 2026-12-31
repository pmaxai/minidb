-- JOIN … USING with computed columns in a subquery that is folded: whose collation compares
CREATE TABLE a (id INTEGER PRIMARY KEY, x INT, p TEXT);
CREATE TABLE d (id INTEGER PRIMARY KEY, y INT, p TEXT COLLATE NOCASE);
INSERT INTO a VALUES (1, 4, 'v'), (2, 4, 'u'), (4, 1, 'v'), (5, 2, NULL);
INSERT INTO d VALUES (1, 5, 'U'), (2, 2, 'U'), (3, 2, 'v'), (4, NULL, 'u');
CREATE VIEW v_a AS SELECT id, (SELECT p) AS p FROM a;
CREATE VIEW v_d AS SELECT id, y, p AS p FROM d;
CREATE VIEW v_e AS SELECT id, (SELECT y) AS y, p AS p FROM d;
WITH s AS (SELECT u1.* FROM v_a AS u0 INNER JOIN v_d AS u1 USING (p)) SELECT s.id, s.y, s.p FROM s, a WHERE s.id = a.id ORDER BY 1, 2;
WITH s AS (SELECT u1.* FROM v_a AS u0 INNER JOIN v_d AS u1 ON u0.p = u1.p) SELECT s.id, s.y, s.p FROM s, a WHERE s.id = a.id ORDER BY 1, 2;
WITH s AS (SELECT u1.* FROM v_a AS u0 INNER JOIN v_e AS u1 USING (p)) SELECT s.id, s.y, s.p FROM s, a WHERE s.id = a.id ORDER BY 1, 2;
WITH s AS (SELECT u1.* FROM v_a AS u0 INNER JOIN v_e AS u1 ON u0.p = u1.p) SELECT s.id, s.y, s.p FROM s, a WHERE s.id = a.id ORDER BY 1, 2;
SELECT s.id, s.y, s.p FROM (SELECT u1.* FROM v_a AS u0 INNER JOIN v_e AS u1 USING (p)) s, a WHERE s.id = a.id ORDER BY 1, 2;
SELECT s.id, s.y, s.p FROM (SELECT u1.* FROM v_a AS u0 INNER JOIN v_e AS u1 USING (p)) s ORDER BY 1, 2;
SELECT s.id, s.y, s.p FROM (SELECT u1.* FROM v_a AS u0 INNER JOIN d AS u1 USING (p)) s, a WHERE s.id = a.id ORDER BY 1, 2;
SELECT s.id, s.y, s.p FROM (SELECT u1.* FROM v_a AS u0 INNER JOIN d AS u1 ON u0.p = u1.p) s, a WHERE s.id = a.id ORDER BY 1, 2;
SELECT s.id, s.y, s.p FROM (SELECT u1.* FROM (SELECT coalesce(p, 1) AS p FROM a) AS u0 INNER JOIN d AS u1 ON u0.p = u1.p) s, a WHERE s.id = a.id ORDER BY 1, 2;
SELECT s.id, s.y, s.p FROM (SELECT u1.* FROM (SELECT coalesce(p, 1) AS p FROM a) AS u0 INNER JOIN d AS u1 USING (p)) s, a WHERE s.id = a.id ORDER BY 1, 2;
