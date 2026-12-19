-- lag/lead (offset per row, NULL or fractional offset = NULL, negative = other direction, default in the current row), first_value/last_value/nth_value over the default frame (partition start to the last peer), as SQLite
CREATE TABLE t (id INTEGER PRIMARY KEY, g TEXT, x INTEGER);
INSERT INTO t VALUES (1,'a',10),(2,'a',20),(3,'b',10),(4,'a',10),(5,'b',NULL),(6,'c',5),(7,'b',10);
SELECT id, lag(x) OVER (ORDER BY id), lead(x, 2, -1) OVER (ORDER BY id), lag(x, -1) OVER (ORDER BY id), lag(x, '1') OVER (ORDER BY id) FROM t;
SELECT id, lag(x, 1.5) OVER (ORDER BY id), lag(x, NULL) OVER (ORDER BY id), lead(g, 1, g || '!') OVER (PARTITION BY g ORDER BY id) FROM t ORDER BY id;
SELECT id, x, first_value(x) OVER (PARTITION BY g ORDER BY x), last_value(id) OVER (PARTITION BY g ORDER BY x), nth_value(id, 2) OVER (PARTITION BY g ORDER BY x) FROM t ORDER BY id;
SELECT id, first_value(id) OVER (), last_value(id) OVER (PARTITION BY g), nth_value(x, 3) OVER (ORDER BY id) FROM t ORDER BY id;
SELECT g, lag(count(*)) OVER (ORDER BY g), lead(sum(x), 1, 0) OVER (ORDER BY g) FROM t GROUP BY g ORDER BY g;
SELECT nth_value(x, 0) OVER () FROM t;
SELECT nth_value(x, NULL) OVER (ORDER BY id) FROM t;
SELECT lag() OVER () FROM t;
SELECT first_value(x, 1) OVER () FROM t;
