-- Found by tools/probe_alter.py: a CHECK goes with the column it was written
-- at and only with that; names that need quotes and functions of the
-- column's name in renamed expressions; the rowid in generated columns and
-- indexes; STORED columns added to an empty table; DEFAULT of an INTEGER
-- PRIMARY KEY; generated columns after REPLACE put a DEFAULT for a NULL.
CREATE TABLE u (a INT, b INT CHECK (b > a), c INT CHECK (c > 1), d TEXT, CHECK (d <> ''));
INSERT INTO u VALUES (1, 2, 3, 'x');
ALTER TABLE u DROP COLUMN a;
ALTER TABLE u DROP COLUMN d;
ALTER TABLE u DROP COLUMN b;
INSERT INTO u VALUES (0, 1, '');
INSERT INTO u VALUES (0, 5, 'z');
ALTER TABLE u DROP COLUMN c;
INSERT INTO u VALUES (7, '');
INSERT INTO u VALUES (7, 'k');
SELECT * FROM u;
CREATE TABLE t(id INTEGER PRIMARY KEY, length TEXT, text INT, g AS (length(length) + CAST(length AS text)), CHECK (length(length) < 9));
CREATE INDEX i ON t(length(length), text) WHERE length(length) > 1;
INSERT INTO t(length, text) VALUES ('12', 3);
ALTER TABLE t RENAME length TO "Order";
ALTER TABLE t RENAME text TO "a ""b""";
INSERT INTO t("Order", "a ""b""") VALUES ('123', 3), ('1234567890', 4);
INSERT INTO t("Order", "a ""b""") VALUES ('123', 3);
SELECT * FROM t WHERE length("Order") = 3;
ALTER TABLE t DROP COLUMN "a ""b""";
DROP INDEX i;
ALTER TABLE t DROP COLUMN "a ""b""";
ALTER TABLE t DROP COLUMN "Order";
ALTER TABLE t RENAME "Order" TO "select";
SELECT * FROM t;
CREATE TABLE r(a INT, b AS (rowid + 1));
CREATE TABLE r(a INT NOT NULL DEFAULT 5, b AS (a * 2) STORED);
ALTER TABLE r ADD c AS (b + 1) STORED;
ALTER TABLE r ADD d AS (rowid) VIRTUAL;
CREATE INDEX ri ON r (rowid + 1);
CREATE INDEX ri ON r (a) WHERE rowid > 1;
INSERT OR REPLACE INTO r(a) VALUES (NULL), (6);
UPDATE OR REPLACE r SET a = NULL WHERE a = 6;
SELECT * FROM r;
ALTER TABLE r ADD e AS (a) STORED;
SELECT name, hidden FROM pragma_table_xinfo('r');
ALTER TABLE r DROP COLUMN a;
CREATE TABLE k(a INTEGER DEFAULT 'x', b INT, PRIMARY KEY (a));
INSERT INTO k(b) VALUES (1), (2);
SELECT * FROM k;
CREATE TABLE only1(a INT, b AS (7));
ALTER TABLE only1 DROP COLUMN a;
ALTER TABLE only1 DROP COLUMN b;
CREATE TABLE au(id INTEGER PRIMARY KEY AUTOINCREMENT, u TEXT UNIQUE, "g h" INT, UNIQUE (u, "g h"));
CREATE VIEW v AS SELECT u FROM au;
SELECT type, name, tbl_name, sql IS NULL, rootpage > 0 FROM sqlite_schema ORDER BY type, name;
SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%' ORDER BY 1;
SELECT m.name, group_concat(p.name) FROM main.sqlite_master m, pragma_table_info(m.name) p WHERE m.type = 'table' AND m.name <> 'sqlite_sequence' GROUP BY 1;
