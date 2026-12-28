-- Conditions with fixed parts: rows without ORDER BY come as SQLite's plan has
-- them, which takes less apart than wherefix.c does.
CREATE TABLE t(id INTEGER PRIMARY KEY, a INT, d INT, n INT NOT NULL);
INSERT INTO t WITH RECURSIVE c(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM c WHERE i<40) SELECT i, (i*17)%23, (i*7)%5, i%3 FROM c;
CREATE TABLE u(id INTEGER PRIMARY KEY, a INT, n INT NOT NULL);
INSERT INTO u SELECT id, id % 6, 1 FROM t WHERE id < 12;
CREATE INDEX ia ON t(a);
SELECT id FROM t WHERE (0 OR a<5) AND d>2;
SELECT id FROM t WHERE (5 IS NULL OR a<5) AND d>2;
SELECT id FROM t WHERE (NOT (a>=5)) AND d>2;
SELECT id FROM t WHERE (NOT NOT a<5) AND d>2;
SELECT id FROM t WHERE (NULL OR a<5) AND d>2;
SELECT id FROM t WHERE (unlikely(a<5)) AND d>2;
SELECT id FROM t WHERE (likely(a<5)) AND d>2;
SELECT id FROM t WHERE (n IS NULL OR a<5) AND d>2;
SELECT id FROM t WHERE (CASE WHEN 1 THEN a<5 END) AND d>2;
SELECT id FROM t WHERE (iif(0, 1, a<5)) AND d>2;
SELECT id FROM t WHERE (NOT 1 OR a<5) AND d>2;
SELECT t.id, u.id FROM t JOIN u ON u.a = t.a WHERE NOT u.id IS NULL;
SELECT t.id, u.id FROM t JOIN u ON u.a = t.a WHERE u.n IS NOT NULL;
SELECT t.id, u.id FROM t JOIN u ON u.a = t.a WHERE NOT u.a IS NULL;
SELECT t.id, u.id FROM t JOIN u ON u.a = t.a WHERE 0 OR u.a = 1;
SELECT t.id, u.id FROM t JOIN u ON u.a = t.a WHERE u.a = 1;
SELECT t.id, u.id FROM t JOIN u ON u.a = t.a WHERE NOT 0;
SELECT t.id, u.id FROM t JOIN u ON u.a = t.a WHERE 5 IS NULL OR u.a = 1;
