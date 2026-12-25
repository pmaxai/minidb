-- keys of a WITHOUT ROWID table changed row by row by an UPDATE with a trigger, until its rows were renumbered: a new row with an old key goes in
CREATE TABLE t(a INT PRIMARY KEY, b , c, d DEFAULT 'dd', UNIQUE(a, c)) WITHOUT ROWID;
CREATE TABLE log(m);
WITH RECURSIVE n(v) AS (SELECT 1 UNION ALL SELECT v + 1 FROM n WHERE v < 60) INSERT OR IGNORE INTO t SELECT (v * 7919) % 120, v % 50, v % 13, v FROM n;
CREATE TRIGGER tr AFTER UPDATE ON t BEGIN INSERT INTO log VALUES (old.a || '>' || new.a); END;
INSERT INTO t VALUES ('c', 'C', 1, 8.5), (20, 17, NULL, NULL), ('A8', 22, '5', 'm'), (3, 34, NULL, NULL), (7, 'B', 6.5, NULL), (0, 7, 7.5, 17);
UPDATE t SET a = a || 'z', b = c WHERE c > 0.5;
INSERT INTO t VALUES ('c', 16, 17, NULL) ON CONFLICT DO NOTHING;
SELECT count(*) FROM t;
SELECT * FROM t WHERE a = 'c';
INSERT INTO t VALUES ('0', 1, 2, 3), (120, 1, 2, 3) ON CONFLICT DO UPDATE SET d = 'twice';
SELECT count(*), sum(d = 'twice') FROM t;
PRAGMA integrity_check;
