-- ORDER BY … DESC over an index walks it backwards (ties last rowid first,
-- as SQLite), with and without LIMIT; terms fixed by WHERE col = const
-- order nothing (forward walk); DESC NULLS FIRST sorts the reversed rows.
CREATE TABLE t (id INTEGER PRIMARY KEY, a INTEGER, b TEXT);
WITH RECURSIVE c(x) AS (SELECT 1 UNION ALL SELECT x + 1 FROM c WHERE x < 120) INSERT INTO t SELECT x, CASE WHEN x % 25 = 0 THEN NULL ELSE x % 4 END, 'b' || (x % 3) FROM c;
CREATE INDEX t_a ON t(a);
SELECT id, a FROM t ORDER BY a DESC LIMIT 6;
SELECT id FROM t WHERE a = 2 ORDER BY a DESC LIMIT 4;
SELECT id, a FROM t ORDER BY a DESC NULLS FIRST LIMIT 6;
SELECT id FROM t ORDER BY id DESC LIMIT 3;
SELECT id FROM t WHERE id < 50 ORDER BY id DESC LIMIT 2 OFFSET 1;
SELECT group_concat(id) FROM (SELECT id FROM t WHERE a = 1 ORDER BY a DESC);
SELECT id, b FROM t ORDER BY b DESC LIMIT 3;
