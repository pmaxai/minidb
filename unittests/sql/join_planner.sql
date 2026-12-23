-- The loops of a join in the order SQLite's planner picks: rows without ORDER BY, ties and group_concat show it.
CREATE TABLE c (id INTEGER PRIMARY KEY, name TEXT, city TEXT);
CREATE TABLE o (id INTEGER PRIMARY KEY, cust INT, item TEXT, qty INT);
CREATE TABLE t (oid INT, tag TEXT, w INT);
CREATE TABLE e (eid INT, boss INT, nm TEXT);
INSERT INTO c VALUES (1, 'ann', 'x'), (2, 'bob', 'y'), (3, 'cid', 'x'), (4, 'dan', 'z');
INSERT INTO o VALUES (1, 1, 'pear', 3), (2, 2, 'fig', 1), (3, 1, 'apple', 9), (4, 1, 'pear', 1), (5, 2, 'date', 2), (6, 1, NULL, 4), (7, 3, 'apple', 2);
INSERT INTO t VALUES (3, 'q', 2), (1, 'b', 2), (3, 'a', 1), (7, 'k', 3), (2, 'm', 1), (9, 'z', 1), (1, 'a', 4);
INSERT INTO e VALUES (30, 1, 'fig'), (12, 2, 'pear'), (7, 1, 'apple'), (44, 3, 'fig'), (5, 1, 'date');
-- a LEFT JOIN whose rows of NULLs the next ON drops is an inner join
SELECT c.name, o.id, t.tag FROM c LEFT JOIN o ON o.cust = c.id JOIN t ON t.oid = o.id;
SELECT c.name, o.id, t.tag FROM c LEFT JOIN o ON o.cust = c.id LEFT JOIN t ON t.oid = o.id WHERE t.tag IS NOT NULL;
SELECT c.name, o.id FROM c LEFT JOIN o ON o.cust = c.id WHERE o.qty BETWEEN 1 AND 3;
SELECT c.name, o.id FROM c LEFT JOIN o ON o.cust = c.id WHERE o.qty > 2 OR o.item = 'date';
-- one that stays: later inner joins may still come first
SELECT c.name, o.item, e.eid FROM c LEFT JOIN o ON o.cust = c.id JOIN e ON e.boss = c.id;
SELECT c.name, o.item, e.eid FROM c LEFT JOIN o ON o.cust = c.id AND o.qty > 3 JOIN e ON e.boss = c.id AND e.eid > 6;
SELECT c.name, o.item, t.tag, e.eid FROM c LEFT JOIN o ON o.cust = c.id LEFT JOIN t ON t.oid = o.id JOIN e ON e.boss = c.id WHERE c.id < 4;
SELECT count(*) FROM c LEFT JOIN o ON o.cust = c.id JOIN e ON e.nm IS o.item OR o.id IS NULL;
-- GROUP BY's sort counts: c outermost saves it
SELECT c.id, group_concat(o.item), group_concat(e.eid) FROM c JOIN o ON o.cust = c.id JOIN e ON e.boss = c.id GROUP BY c.id;
SELECT c.name, group_concat(o.item), group_concat(e.eid) FROM c JOIN o ON o.cust = c.id JOIN e ON e.boss = c.id GROUP BY c.name;
SELECT * FROM o, t WHERE t.oid = o.id AND o.id IN (1, 3);
CREATE INDEX o_cust ON o (cust);
CREATE INDEX o_item ON o (item);
CREATE INDEX t_oid ON t (oid);
-- walked in an index's order, from its end for DESC
SELECT o.cust, o.id, e.eid FROM o LEFT JOIN e ON e.nm = o.item ORDER BY o.cust DESC;
SELECT o.cust, o.id, e.eid FROM o LEFT JOIN e ON e.nm = o.item ORDER BY o.cust;
SELECT o.id, t.w FROM o LEFT JOIN t ON t.oid = o.id;
SELECT o.cust, o.id, c.name FROM c LEFT JOIN o ON o.cust = c.id WHERE o.cust > 1;
SELECT c.name, o.item FROM c JOIN o ON o.cust = c.id WHERE o.cust IN (3, 1);
SELECT c.name, (SELECT group_concat(t.tag) FROM o JOIN t ON t.oid = o.id WHERE o.cust = c.id) FROM c;
SELECT c.name, (SELECT group_concat(o.item) FROM o LEFT JOIN t ON t.oid = o.id WHERE o.cust = c.id AND t.w < 3) FROM c;
SELECT o.item FROM o WHERE (SELECT count(*) FROM e WHERE e.nm = o.item) >= 0;
SELECT count(*), min(o.cust) FROM o;
-- a name no table has, in a subquery that no row runs
SELECT c.name, CASE WHEN o.id > 100 THEN (SELECT o.nosuch) END FROM c LEFT JOIN o ON o.item = c.name;
-- an inner join's ON that a LEFT JOIN's row fails: no row of NULLs for it instead
SELECT c.name, o.id, e.eid FROM c LEFT JOIN o ON o.cust = c.id JOIN e ON e.nm IS o.item OR o.id IS NULL;
