-- window min and max keep the last of equal values where frames move on; a REAL that passes through makes a sum REAL
CREATE TABLE m(id INTEGER PRIMARY KEY, d, n TEXT COLLATE NOCASE);
INSERT INTO m(d, n) VALUES (1, 'a'), (1.0, 'A'), (2, 'b'), (1, 'B'), (2.0, 'a'), (0, 'A');
SELECT id, min(d) OVER w, max(d) OVER w, min(n) OVER w, max(n) OVER w FROM m WINDOW w AS (ORDER BY id ROWS BETWEEN 2 PRECEDING AND CURRENT ROW);
SELECT id, min(d) OVER w, max(d) OVER w, min(n) OVER w, max(n) OVER w FROM m WINDOW w AS (ORDER BY id ROWS BETWEEN 1 PRECEDING AND UNBOUNDED FOLLOWING);
SELECT id, min(d) OVER w, max(d) OVER w, min(n) OVER w, max(n) OVER w FROM m WINDOW w AS (ORDER BY id ROWS BETWEEN 1 PRECEDING AND 1 FOLLOWING EXCLUDE CURRENT ROW);
SELECT id, min(d) OVER w, max(d) OVER w, min(n) OVER w, max(n) OVER w FROM m WINDOW w AS (ORDER BY id);
SELECT id, min(d) FILTER (WHERE id > 1) OVER w, max(d) FILTER (WHERE d < 2) OVER w FROM m WINDOW w AS (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 1 FOLLOWING);
SELECT min(d), max(d), min(n), max(n) FROM m;
SELECT id, sum(d) OVER (ORDER BY id ROWS BETWEEN 1 FOLLOWING AND 2 FOLLOWING), sum(d) OVER (ORDER BY id ROWS BETWEEN 2 PRECEDING AND 1 PRECEDING), sum(d) OVER (ORDER BY id ROWS BETWEEN 4 FOLLOWING AND UNBOUNDED FOLLOWING), count(*) OVER (ORDER BY id ROWS BETWEEN 1 PRECEDING AND 3 PRECEDING) FROM m;
