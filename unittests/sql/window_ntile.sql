-- percent_rank(), cume_dist(), ntile(n) OVER (…) as SQLite: per partition; ntile's first total % n groups get one row more; n read from the partition's first row and must be a positive integer
CREATE TABLE t(a, b, c); INSERT INTO t VALUES (1, 'x', 5), (2, 'x', 3), (2, 'y', 1), (NULL, 'y', 4), (3, 'x', 2), (4, 'x', 9), (2, 'z', 0);
SELECT a, b, percent_rank() OVER (ORDER BY a), cume_dist() OVER (ORDER BY a), ntile(3) OVER (ORDER BY a, c) FROM t ORDER BY a, c;
SELECT b, a, percent_rank() OVER (PARTITION BY b ORDER BY a DESC), cume_dist() OVER (PARTITION BY b ORDER BY a DESC), ntile(2) OVER (PARTITION BY b ORDER BY c) FROM t ORDER BY b, a, c;
SELECT c, ntile(10) OVER (ORDER BY c), ntile('2') OVER (ORDER BY c), ntile(2.7) OVER (ORDER BY c), percent_rank() OVER (), cume_dist() OVER () FROM t ORDER BY c;
SELECT b, ntile(2) OVER (ORDER BY count(*)), cume_dist() OVER (ORDER BY count(*) DESC) FROM t GROUP BY b ORDER BY b;
SELECT ntile(0) OVER (ORDER BY a) FROM t;
SELECT ntile(NULL) OVER (ORDER BY a) FROM t;
SELECT ntile() OVER (ORDER BY a) FROM t;
SELECT percent_rank(1) OVER (ORDER BY a) FROM t;
