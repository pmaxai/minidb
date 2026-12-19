-- Indexes are used at any table size (as SQLite's planner does), so rows
-- found by an index range or IN list come in index order on tiny tables
-- too: group_concat and LIMIT without ORDER BY give SQLite's answer.
-- GROUP BY with one term, a sorter and one DESC ORDER BY term: groups in
-- descending order (ties last key first), as SQLite 3.53.
CREATE TABLE t (k, j INTEGER, s TEXT);
INSERT INTO t VALUES ('d', 3, 'p'), ('b', 1, 'q'), ('a', 2, 'r'), ('c', 1, 's'), ('e', 2, 't'), ('b', 3, 'u'), (NULL, 0, 'v'), ('a', 1, 'w');
CREATE INDEX t_j ON t(j);
SELECT group_concat(s) FROM t WHERE j > 1;
SELECT s FROM t WHERE j IN (3, 1) LIMIT 3;
SELECT k, group_concat(s) FROM t WHERE j >= 1 GROUP BY k;
SELECT k, count(*) FROM t GROUP BY k ORDER BY count(*) DESC;
SELECT k, count(*) FROM t GROUP BY k ORDER BY count(*) DESC, k;
SELECT j, count(*) FROM t GROUP BY j ORDER BY count(*) DESC;
SELECT k, j, count(*) FROM t GROUP BY k, j ORDER BY 3 DESC LIMIT 4;
