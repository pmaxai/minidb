-- conditions compute only what decides them (a wrong ESCAPE is an error only where it is computed)
CREATE TABLE t(a INT, b INT, CHECK (b > 0 OR a = 5 OR like('a', 'b', 'cc')));
INSERT INTO t VALUES(1, NULL), (2, 1), (NULL, 3);
INSERT INTO t VALUES(5, NULL), (5, 0);
SELECT CASE WHEN b AND like('a', 'b', 'cc') THEN 1 ELSE 2 END FROM t WHERE a = 1;
SELECT b AND like('a', 'b', 'cc') FROM t WHERE a = 1;
SELECT iif(NOT (b OR like('a', 'b', 'cc')), 1, 2) FROM t WHERE a = 1;
SELECT count(*) FILTER (WHERE a BETWEEN b AND like('a', 'b', 'cc')) FROM t WHERE a = 1;
SELECT a, b FROM t WHERE a BETWEEN b + 10 AND like('a', 'b', 'cc');
SELECT a, b FROM t WHERE a NOT BETWEEN 10 AND like('a', 'b', 'cc') ORDER BY 1;
SELECT a FROM t WHERE (b IS NULL AND NULL AND like('a', 'b', 'cc')) IS NOT TRUE ORDER BY 1;
SELECT CASE WHEN (like('a', 'b', 'cc') OR 1) THEN 'yes' END, CASE WHEN (like('a', 'b', 'cc') AND 0) THEN 'yes' ELSE 'no' END;
SELECT (NULL AND 0) IS NULL, (NULL OR 1) IS TRUE, (NULL AND 1) IS TRUE, (NULL AND 1) IS FALSE, (NULL AND 1) IS NOT FALSE, (0 OR NULL) IS NOT TRUE;
DELETE FROM t WHERE a = 2 AND NULL BETWEEN 1 AND like('a', 'b', 'cc');
UPDATE t SET b = 7 WHERE a = 5 AND (b = 7 OR NULL) IS NOT TRUE;
SELECT * FROM t ORDER BY 1, 2;
