-- REPLACE deletes rows whose texts the new rows were read from: they live
-- until those are stored (dml_insert.c let_go; freed memory was stored).
CREATE TABLE t(id INTEGER PRIMARY KEY, d TEXT, u INT UNIQUE);
WITH RECURSIVE n(i) AS (SELECT 1 UNION ALL SELECT i+1 FROM n WHERE i < 12) INSERT INTO t SELECT i, 'a long text of row '||i, i*10 FROM n;
REPLACE INTO t SELECT id+5, d, u+1000 FROM t WHERE id > 4;
SELECT * FROM t;
REPLACE INTO t(d, u) SELECT d, u FROM t WHERE id > 6;
SELECT * FROM t;
INSERT INTO t SELECT id-3, d, u+7 FROM t WHERE id > 6 ON CONFLICT(id) DO UPDATE SET d = excluded.d || '!', u = excluded.u + t.u;
SELECT * FROM t;
INSERT INTO t(id, d, u) SELECT id+1, d, u+1 FROM t ORDER BY id ON CONFLICT(id) DO UPDATE SET d = excluded.d;
SELECT * FROM t;
