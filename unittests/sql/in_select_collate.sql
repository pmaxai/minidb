-- x IN (SELECT y ...) compares as x = y: explicit COLLATE on either side,
-- else x's column collation, else y's; the hash set made from the second
-- row on keeps it (it once compared texts in BINARY), and COLLATE keeps
-- its operand's affinity.
CREATE TABLE t (s TEXT COLLATE NOCASE, p TEXT, i INTEGER);
INSERT INTO t VALUES ('x', 'x', 1), ('y', 'y', 2), ('abc', 'abc', 3), ('ABC', 'ABC', 4), ('aBc', 'aBc', 5), ('abc  ', 'abc  ', 6);
CREATE TABLE u (v TEXT, n TEXT COLLATE NOCASE, w TEXT COLLATE RTRIM);
INSERT INTO u VALUES ('ABC', 'ABC', 'abc'), ('q1', 'q1', 'q1'), ('q2', 'q2', 'q2'), ('q3', 'q3', 'q3'), ('q4', 'q4', 'q4'),
  ('q5', 'q5', 'q5'), ('q6', 'q6', 'q6'), ('q7', 'q7', 'q7'), ('q8', 'q8', '1');
SELECT s, s IN (SELECT v FROM u) FROM t;
SELECT p, p COLLATE NOCASE IN (SELECT v FROM u) FROM t;
SELECT p, p IN (SELECT v COLLATE NOCASE FROM u) FROM t;
SELECT p, p IN (SELECT n FROM u) FROM t;
SELECT p, p || '' IN (SELECT n FROM u) FROM t;
SELECT p, p || '' IN (SELECT w FROM u) FROM t;
SELECT p, p IN (SELECT v FROM u) FROM t;
SELECT count(*) FROM t WHERE s IN (SELECT v FROM u);
SELECT 1 IN (SELECT w COLLATE NOCASE FROM u), 1 IN (SELECT w FROM u), 1 = ('1' COLLATE NOCASE);
